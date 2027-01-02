// SPDX-License-Identifier: BSD-2-Clause-Patent
// One ADSP client services both directions and dispatches their independent graph and data replies.
// Portable AudioReach encoders, sequencing and completion tracking are from Sm8750Audio.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <LogLine.h>
#include "BaldurAudioBoard.h"
#include "Hardware.h"
#include "HardwareJobs.h"
#include "AudioRecovery.h"
#include "AudioSleepGuard.h"
#include "AudioIdleGuard.h"
#include "AudioChannelSwap.h"
#include "BaldurAudioDp.h"
#include "AudioPcm.h"
#include "CapturePipeline.h"
#include "OutputVolume.h"
#include "AudioSequence.h"
#include "Sm8750Gpr.h"
#include "Sm8750AdspContract.h"
#include "Sm8750PowerContract.h"
extern "C" void baldur_adsp_irq_counters(uint64_t *irqs,uint64_t *wakeups,uint64_t *fallbacks);
SYSCTL_DECL(_machdep);
namespace {
using namespace baldur;
// Linux AudioReach constrains playback periods to 480-frame (10 ms) steps (q6apm-dai.c); depth=4 (40 ms in-flight).
#if defined(BALDUR_AUDIO_SM8850) && BALDUR_AUDIO_SM8850
constexpr unsigned playbackChannels=BALDUR_AUDIO_I2S_CHANNELS;
#else
constexpr unsigned playbackChannels=4;
#endif
constexpr unsigned periodFrames=480, periodBytes=periodFrames*playbackChannels*sizeof(int16_t), depth=4;
// Kaanapali ADSP responses on adsp_apps can exceed 512 bytes (tb323fu-linux patch 0077).
constexpr unsigned queueSize=40, slots=16, rxMaxBytes=1024u;
// Linux audioreach_send_cmd_sync and q6apm_send_cmd_sync wait 5 s for an answer.
constexpr unsigned answerMs=5000, spfPauseMs=500;
static_assert(slots*periodBytes<=pcmDirectionBytes,"periods must fit their actual mapping");
static_assert(rxMaxBytes<=SM8750_ADSP_MAX_MESSAGE,"GLINK intent size must fit BaldurAdsp contract");
IOService *service;
IOLock *lock;
Sm8750AdspChannel *channel;
unsigned gAudioMode=3u;
struct Message { uint8_t bytes[rxMaxBytes]; unsigned size; uint64_t rxTime; };
RxRing<Message,queueSize> rx;
uint64_t rxOversize;
DspLink link;
unsigned volume=100;
bool wakeup, requested, mute, available, inputAvailable, servicePublished;
// This predicate is shared with a free worker function, not IOService's PM state.
bool gChannelRegistrationComplete, gWorkerExited;
ArSpeakerPlan plan;
ArSeq seq;
ArPump pump;
GprSpfProbe probe;
uint64_t commandDeadline, probeDeadline, probeSentAt;
unsigned generation, graphStarts, graphStops;
bool started, cleaning, streaming, tdmClockHeld, acquiringHeldClock, releasingHeldClock;
DspSession dsp;
GraphLeftovers leftovers;
Amplifiers amps;
AudioSleepGuard sleepGuard;
AudioIdleGuard idleGuard;
AudioChannelSwapState swapState;
uint64_t nextTouchRotSyncMs;
struct sysctl_oid gSwapModeOid, gRotationOid;
bool gAudioSysctlsRegistered;
IONotifier *sleepNotifier;
bool playbackActiveLocked;
Sm8750OutputSink outputSink;
uint32_t playbackEpoch, openedEpoch, attemptedEpoch=~0u, failedEpoch;
bool priming, primeHaveBase, readyNotified;
uint64_t primeBaseHost, lastWriteDoneTime, periodTicks;
struct PlaybackStats {
    uint64_t periods, zeroPadPeriods, missingFrames, droppedFrames, maxReturnUs, lastReturnUs;
    uint32_t fifoMin, fifoMax;
};
PlaybackStats stats;
uint64_t sessionIrqStart, sessionWakeStart, sessionFallbackStart;

void setStreaming(bool on) {
    IOLockLock(lock);
    streaming=on;
    IOLockUnlock(lock);
}
Sm8750OutputSink snapshotSink() {
    IOLockLock(lock);
    Sm8750OutputSink s=outputSink;
    IOLockUnlock(lock);
    return s;
}

void wake() {
    wakeup=true;
    IOLockWakeup(lock,&wakeup,true);
}
void publishChannelSwapProperties(bool swapEffective,uint32_t modeRaw,uint32_t rotDeg) {
    if(!service) return;
    service->setProperty("PlaybackChannelSwap",swapEffective?kOSBooleanTrue:kOSBooleanFalse);
    service->setProperty("PlaybackChannelSwapMode",uint64_t(modeRaw),32);
    service->setProperty("PlaybackDisplayRotation",uint64_t(rotDeg),32);
}
bool applyDisplayRotation(uint32_t raw,const char *source) {
    if(!lock) return false;
    IOLockLock(lock);
    const uint32_t prevDeg=swapState.rotationDegrees;
    const bool prevSwap=swapState.effectiveSwap();
    const bool valid=swapState.setRotation(raw);
    const uint32_t newDeg=swapState.rotationDegrees;
    const bool newSwap=swapState.effectiveSwap();
    const uint32_t modeRaw=uint32_t(swapState.mode);
    IOLockUnlock(lock);
    if(!valid) return false;
    if(newDeg!=prevDeg || newSwap!=prevSwap) {
        publishChannelSwapProperties(newSwap,modeRaw,newDeg);
        IOLog("BaldurAudio: display rotation=%u deg via %s -> speaker L/R swap=%d (mode=%s)\n",
              newDeg,source?source:"update",newSwap?1:0,
              modeRaw==1?"normal":modeRaw==2?"swap":"auto");
    }
    return true;
}
bool applyChannelSwapMode(uint32_t raw,const char *source) {
    if(!lock) return false;
    IOLockLock(lock);
    const uint32_t prevMode=uint32_t(swapState.mode);
    const bool prevSwap=swapState.effectiveSwap();
    const bool valid=swapState.setMode(raw);
    const uint32_t newMode=uint32_t(swapState.mode);
    const uint32_t deg=swapState.rotationDegrees;
    const bool newSwap=swapState.effectiveSwap();
    IOLockUnlock(lock);
    if(!valid) return false;
    if(newMode!=prevMode || newSwap!=prevSwap) {
        publishChannelSwapProperties(newSwap,newMode,deg);
        IOLog("BaldurAudio: channel swap mode=%u via %s -> speaker L/R swap=%d (rot=%u)\n",
              newMode,source?source:"update",newSwap?1:0,deg);
    }
    return true;
}
void syncTouchRotation() {
    if(!lock) return;
    IOLockLock(lock);
    const bool isAuto=(swapState.mode==ChannelSwapMode::Auto);
    IOLockUnlock(lock);
    if(!isAuto) return;
    OSDictionary *match=IOService::serviceMatching("BaldurTouchHID");
    if(!match) return;
    if(OSIterator *it=IOService::getMatchingServices(match)) {
        while(OSObject *o=it->getNextObject()) {
            IOService *touch=OSDynamicCast(IOService,o);
            if(!touch) continue;
            OSObject *prop=touch->copyProperty("baldur-touch-rotation");
            OSNumber *num=OSDynamicCast(OSNumber,prop);
            if(num) {
                (void)applyDisplayRotation(num->unsigned32BitValue(),"BaldurTouchHID");
                OSSafeReleaseNULL(prop);
                break;
            }
            OSSafeReleaseNULL(prop);
        }
        it->release();
    }
    match->release();
}
int sysctlChannelSwap(struct sysctl_oid *oidp,void *,int,struct sysctl_req *req) {
    if(!lock) return ENOENT;
    IOLockLock(lock);
    int value=int(swapState.mode);
    IOLockUnlock(lock);
    const int err=sysctl_handle_int(oidp,&value,0,req);
    if(err || !req->newptr) return err;
    return applyChannelSwapMode(uint32_t(value),"sysctl")?0:EINVAL;
}
int sysctlDisplayRotation(struct sysctl_oid *oidp,void *,int,struct sysctl_req *req) {
    if(!lock) return ENOENT;
    IOLockLock(lock);
    int value=int(swapState.rotationDegrees);
    IOLockUnlock(lock);
    const int err=sysctl_handle_int(oidp,&value,0,req);
    if(err || !req->newptr) return err;
    return applyDisplayRotation(uint32_t(value),"sysctl")?0:EINVAL;
}
void registerAudioSysctls() {
    if(gAudioSysctlsRegistered) return;
    bzero(&gSwapModeOid,sizeof gSwapModeOid);
    gSwapModeOid.oid_parent=&sysctl__machdep_children;
    gSwapModeOid.oid_number=OID_AUTO;
    gSwapModeOid.oid_kind=int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gSwapModeOid.oid_name="baldur_audio_channel_swap";
    gSwapModeOid.oid_handler=sysctlChannelSwap;
    gSwapModeOid.oid_fmt="I";
    gSwapModeOid.oid_descr="BaldurAudio speaker L/R channel swap: 0=auto(rotation), 1=normal, 2=swap";
    gSwapModeOid.oid_version=SYSCTL_OID_VERSION;
    sysctl_register_oid(&gSwapModeOid);

    bzero(&gRotationOid,sizeof gRotationOid);
    gRotationOid.oid_parent=&sysctl__machdep_children;
    gRotationOid.oid_number=OID_AUTO;
    gRotationOid.oid_kind=int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gRotationOid.oid_name="baldur_audio_rotation";
    gRotationOid.oid_handler=sysctlDisplayRotation;
    gRotationOid.oid_fmt="I";
    gRotationOid.oid_descr="BaldurAudio display rotation in degrees (0, 90, 180, 270 or 0..3)";
    gRotationOid.oid_version=SYSCTL_OID_VERSION;
    sysctl_register_oid(&gRotationOid);
    gAudioSysctlsRegistered=true;
}
void linkState(void *,int state) {
    IOLockLock(lock);
    const bool changed=link.state(state);
    wake(); IOLockUnlock(lock);
    if(changed) IOLog("BaldurAudio: adsp_apps link callback up=%d\n",state);
}
void receive(void *,const uint8_t *data,uint32_t size) {
    const uint64_t rxTime=mach_absolute_time();
    IOLockLock(lock);
    Message *m=size>rxMaxBytes?nullptr:rx.reserve();
    if(size>rxMaxBytes) ++rxOversize;
    if(m) { m->size=size; m->rxTime=rxTime; memcpy(m->bytes,data,size); rx.commit(); }
    wake(); IOLockUnlock(lock);
}
void running(void *,int out,int input) {
    IOLockLock(lock);
    const bool wasOut=requested;
    requested=gAudioMode>=2u && out!=0;
    if(requested && !wasOut) ++playbackEpoch;
    if(gAudioMode>=3u) baldurcapture::requestLocked(input);
    wake(); IOLockUnlock(lock);
}
unsigned play(void *,const int16_t *,unsigned count) {
    IOLockLock(lock);
    if(requested) stats.droppedFrames+=count;
    IOLockUnlock(lock);
    return 0;
}
void bindOutput(void *,const Sm8750OutputSink *sink) {
    IOLockLock(lock);
    outputSink=sink?*sink:Sm8750OutputSink{};
    IOLockUnlock(lock);
}
void control(void *,int level,int muted) {
    IOLockLock(lock);
    if(level>=0) volume=level>100?100:level;
    if(muted>=0) mute=muted;
    const uint32_t gainQ15=mute?0u:uint32_t(baldur_output_volume_q15(int(volume)));
    IOLockUnlock(lock);
    if(service) service->setProperty("PlaybackGainQ15",gainQ15,32);
}
unsigned capture(void *,int16_t *stereo,unsigned count) {
    IOLockLock(lock);
    unsigned n=inputAvailable ? baldurcapture::popLocked(stereo,count) : 0;
    IOLockUnlock(lock);
    return n;
}
void inputControl(void *,int level,int muted) {
    IOLockLock(lock);
    baldurcapture::controlLocked(level,muted);
    IOLockUnlock(lock);
}
const Sm8750PcmTransport transport={"Baldur AudioReach",nullptr,periodFrames*depth,240u*4u,
                                    running,play,capture,control,inputControl,bindOutput};

void publishReady(bool out,bool input) {
    IOLockLock(lock);
    bool outChanged=available!=out, inputChanged=inputAvailable!=input;
    available=out; inputAvailable=input;
    IOLockUnlock(lock);
    if(!outChanged && !inputChanged) return;
    if(outChanged) service->setProperty("PlaybackTransportReady",out?kOSBooleanTrue:kOSBooleanFalse);
    if(inputChanged) service->setProperty("CaptureTransportReady",input?kOSBooleanTrue:kOSBooleanFalse);
    if(!servicePublished && (out || input)) { servicePublished=true; service->registerService(); }
    service->messageClients(kIOMessageServicePropertyChange);
}
void fill(unsigned slot,bool pullNow,uint64_t hostTime) {
    auto *dst=static_cast<int16_t *>(pcmAt(slot*periodBytes));
    if(!pullNow) {
        bzero(dst,periodBytes);
        dmaClean(dst,periodBytes);
        return;
    }
    int16_t stereo[periodFrames*2];
    const Sm8750OutputSink sink=snapshotSink();
    unsigned n=sink.pull?sink.pull(sink.context,stereo,periodFrames,hostTime):0;
    if(n>periodFrames) n=periodFrames;
    IOLockLock(lock);
    const unsigned vol=volume;
    const bool muted=mute;
    const bool swapLR=swapState.effectiveSwap();
    ++stats.periods;
    if(n<periodFrames) {
        ++stats.zeroPadPeriods;
        stats.missingFrames+=periodFrames-n;
    }
    IOLockUnlock(lock);
    const int32_t gain=muted?0:baldur_output_volume_q15(int(vol));
    for(unsigned j=0;j<n;++j) {
        const int16_t rawLeft=int16_t(baldur_output_scale_sample(stereo[2*j],gain));
        const int16_t rawRight=int16_t(baldur_output_scale_sample(stereo[2*j+1],gain));
        int16_t left=0, right=0;
        pickStereoChannels(rawLeft,rawRight,swapLR,left,right);
#if defined(BALDUR_AUDIO_SM8850) && BALDUR_AUDIO_SM8850
        *dst++=left; *dst++=right;
#else
        *dst++=left; *dst++=right; *dst++=left; *dst++=right;
#endif
    }
    if(n<periodFrames) bzero(dst,(periodFrames-n)*playbackChannels*sizeof(int16_t));
    dmaClean(pcmAt(slot*periodBytes),periodBytes);
}
void abortGraph(int error, bool disconnected) {
    if(!started) return;
    ar_seq_abort(&seq,error,disconnected);
    setStreaming(false);
}
int ampsOnJob(void *context) { return runHardwareAction(ampsOn,context); }
int ampsOffJob(void *context) { return runHardwareAction(ampsOff,context); }
void notifyStopped() {
    const Sm8750OutputSink sink=snapshotSink();
    if(sink.stopped) sink.stopped(sink.context,1);
}
void speakerPlan() {
    pump = {};
    ar_speaker_defaults(&plan);
    plan.buffer_phys=pcmIova;
    plan.buffer_bytes=pcmDirectionBytes;
    plan.amps_on=ampsOnJob; plan.amps_off=ampsOffJob;
}
// One build per open; a failed one is tried again at the next open.
bool beginGraph(uint32_t epoch) {
    attemptedEpoch=openedEpoch=epoch;
    syncTouchRotation();
    nextTouchRotSyncMs=nowMs()+500u;
    if(!preparePlaybackHardware()) {
        IOLog("BaldurAudio: playback hardware preparation failed\n");
        service->setProperty("PlaybackStartupPhase","hardware preparation failed; tried again at the next open");
        return false;
    }
    if(amps.probeAtOpen()) {
        amps.probed(ampsProbe());
        ampsReportDiagnostics(service);
        service->setProperty("PlaybackAmplifiers",amps.ready?"ready":"probe failed; probed again at the next open");
        if(!amps.ready) return false;
    }
    speakerPlan();
    unsigned n;
    if(leftovers.uncertain) {
        auto *steps=ar_speaker_steps(&n);
        ar_seq_init_cleanup(&seq,steps,n,AR_PORT_APM,AR_PORT_PRM,0x1000+(generation++%255)*0x200,&plan,leftovers.handle);
        cleaning=true;
        IOLog("BaldurAudio: clearing the unconfirmed state of the last speaker graph before this open\n");
    } else {
        const bool holdClock=!sm8750power::llccIslandReady();
        acquiringHeldClock=!tdmClockHeld && holdClock;
        releasingHeldClock=tdmClockHeld && !holdClock;
        auto *steps=ar_speaker_steps_held(tdmClockHeld?1:0,holdClock?1:0,&n);
        ar_seq_init(&seq,steps,n,AR_PORT_APM,AR_PORT_PRM,0x1000+(generation++%255)*0x200,&plan);
        cleaning=false;
    }
    baldur_adsp_irq_counters(&sessionIrqStart,&sessionWakeStart,&sessionFallbackStart);
    priming=false; primeHaveBase=false; readyNotified=false;
    started=true; setStreaming(false);
    return true;
}
void closeGraph(uint32_t currentEpoch) {
    if(cleaning) {
        leftovers.cleaned(seq);
        tdmClockHeld=false; cleaning=false; started=false;
        IOLog("BaldurAudio: speaker cleanup %s, undo answers refused %u, unanswered %u\n",
              leftovers.uncertain?"unconfirmed":"done",seq.undo_errors,seq.timeouts);
        IOLockLock(lock);
        const bool wanted=requested && playbackEpoch==openedEpoch;
        IOLockUnlock(lock);
        if(!leftovers.uncertain && wanted && beginGraph(openedEpoch)) return;
        releasePlaybackHardware();
        if(wanted) notifyStopped();
        return;
    }
    if(acquiringHeldClock && seq.done>=1 && !seq.dsp_down) {
        tdmClockHeld=true;
        service->setProperty("PlaybackPRMHeldForIsland",kOSBooleanTrue);
        IOLog("BaldurAudio: holding TDM PRM clock across closes (LLCC ISLAND1 not reserved)\n");
    }
    if(releasingHeldClock && !seq.undo_errors && !seq.dsp_down) {
        tdmClockHeld=false;
        service->setProperty("PlaybackPRMHeldForIsland",kOSBooleanFalse);
    }
    acquiringHeldClock=releasingHeldClock=false;
    leftovers.closed(seq);
    amps.closed(seq);
    if(leftovers.uncertain) tdmClockHeld=false;   // the cleanup at the next open releases it
    if(!tdmClockHeld) releasePlaybackHardware();
    if(seq.state==ArSeqDown) {
        ++graphStops;
        service->setProperty("PlaybackGraphStops",graphStops,32);
        service->setProperty("PlaybackLastReturnedPeriods",pump.returned,32);
    }
    PlaybackStats snap;
    IOLockLock(lock);
    snap=stats;
    stats={};
    streaming=false;
    IOLockUnlock(lock);
    service->setProperty("PlaybackLastPeriods",snap.periods,64);
    service->setProperty("PlaybackLastZeroPadPeriods",snap.zeroPadPeriods,64);
    service->setProperty("PlaybackLastMissingFrames",snap.missingFrames,64);
    service->setProperty("PlaybackLastDroppedFrames",snap.droppedFrames,64);
    service->setProperty("PlaybackLastFifoMinFrames",snap.fifoMin,32);
    service->setProperty("PlaybackLastFifoMaxFrames",snap.fifoMax,32);
    service->setProperty("PlaybackLastMaxReturnUs",snap.maxReturnUs,64);
    service->setProperty("PlaybackUnconfirmedClose",leftovers.uncertain?kOSBooleanTrue:kOSBooleanFalse);
    ampsReportDiagnostics(service);
    uint64_t irqNow=0, wakeNow=0, fallbackNow=0;
    baldur_adsp_irq_counters(&irqNow,&wakeNow,&fallbackNow);
    baldur_log::logf("BaldurAudio: ",
          "playback stats session %u periods %llu zero-pad %llu missing-frames %llu dropped-frames %llu fifo-min %u fifo-max %u max-return-us %llu adsp-irqs %llu adsp-wakeups %llu adsp-fallbacks %llu",
          graphStarts,(unsigned long long)snap.periods,(unsigned long long)snap.zeroPadPeriods,
          (unsigned long long)snap.missingFrames,(unsigned long long)snap.droppedFrames,
          snap.fifoMin,snap.fifoMax,(unsigned long long)snap.maxReturnUs,
          (unsigned long long)(irqNow-sessionIrqStart),
          (unsigned long long)(wakeNow-sessionWakeStart),
          (unsigned long long)(fallbackNow-sessionFallbackStart));
    IOLog("BaldurAudio: graph closed error %d step %s status %#x undo errors %u, returned periods %u, starts %u stops %u\n",
          seq.error,ar_seq_step_name(&seq,seq.failed_step),seq.error_status,seq.undo_errors,pump.returned,
          graphStarts,graphStops);
    // A stream that ran and then failed is rebuilt for the same open.
    if(readyNotified && seq.error) attemptedEpoch=~0u;
    const bool wakeStart=!readyNotified && openedEpoch==currentEpoch;
    started=false; priming=false; readyNotified=false;
    if(wakeStart) notifyStopped();
}
void advance(uint64_t now,bool output,bool allowCommand,uint32_t currentEpoch) {
    uint8_t packet[GPR_MAX_PACKET];
    if(seq.state==ArSeqWaiting && now>=commandDeadline) ar_seq_timeout(&seq);
    if(!cleaning && seq.state==ArSeqUp && !output && (!streaming||!pump.in_flight)) {
        ar_seq_stop(&seq); setStreaming(false);
    }
    uint32_t n=allowCommand?ar_seq_next(&seq,packet,sizeof(packet)):0;
    if(n) {
        if(sm8750_adsp_send(channel,packet,n)) ar_seq_timeout(&seq);
        commandDeadline=now+answerMs;
    }
    if(!cleaning && seq.state==ArSeqUp && !streaming && output) {
        uint64_t address;
        if(ar_dsp_address(pcmIova,plan.stream_id,&address) ||
           ar_pump_init(&pump,address,seq.handle,AR_PORT_DATA,slots,periodBytes,depth,500)) {
            abortGraph(ArSeqErrBuild,false); return;
        }
        pump.token_base=0x4000u+((generation-1)&0xffu)*slots;
        priming=true; primeHaveBase=false; readyNotified=false;
        setStreaming(true);
        ++graphStarts;
        service->setProperty("PlaybackGraphStarts",graphStarts,32);
        IOLog("BaldurAudio: speaker graph running, handle %#x, period %u frames, starts %u\n",
              seq.handle,periodFrames,graphStarts);
    }
    if(streaming) {
        while(output) {
            int slot=ar_pump_free_slot(&pump);
            if(slot<0) break;
            const bool pullNow=!priming && readyNotified && pump.returned>depth;
            fill(slot,pullNow,lastWriteDoneTime);
            n=ar_pump_write(&pump,packet,sizeof(packet),uint32_t(now));
            if(!n || sm8750_adsp_send(channel,packet,n)) { abortGraph(ArSeqErrAnswer,false); return; }
        }
        if(ar_pump_check(&pump,uint32_t(now))) { abortGraph(ArSeqErrTimeout,false); return; }
    }
    if(seq.state==ArSeqDown || seq.state==ArSeqFailed) closeGraph(currentEpoch);
}
void packet(const Message &m) {
    if(probe.state!=SpfReady) {
        const unsigned replies=probe.answers+probe.errors+probe.ignored;
        const int result=gpr_spf_receive(&probe,m.bytes,m.size);
        if(probe.state==SpfIdle) probeDeadline=probeSentAt+spfPauseMs;
        if(!replies || result==SpfIsReady) {
            GprPacket packet={};
            const int decoded=gpr_decode(m.bytes,m.size,&packet);
            IOLog("BaldurAudio: SPF rx decode %d result %d opcode %#x token %u dst_port %#x status %#x\n",
                  decoded,result,packet.opcode,packet.token,packet.dst_port,probe.last_status);
        }
        return;
    }
    if(baldur_dp_audio_answer_raw(m.bytes,m.size)) return;
    ArAnswer answer={};
    int kind=ar_parse(m.bytes,m.size,&answer);
    if(answer.src_domain!=GPR_DOMAIN_ADSP || answer.dst_domain!=GPR_DOMAIN_APPS) return;
    if(started && seq.state==ArSeqWaiting && answer.token==seq.pending_token &&
       answer.dst_port==seq.pending_port) ar_seq_receive(&seq,m.bytes,m.size);
    if(streaming && answer.opcode==AR_OP_WRITE_DONE && answer.dst_port==AR_PORT_DATA &&
       answer.token>=pump.token_base && answer.token-pump.token_base<slots) {
        if(kind!=ArWriteDone || ar_pump_done(&pump,&answer)<0) abortGraph(ArSeqErrAnswer,false);
        else {
            const uint64_t nowUs=nowNs()/1000;
            if(stats.lastReturnUs) {
                const uint64_t gap=nowUs>stats.lastReturnUs?nowUs-stats.lastReturnUs:0;
                if(gap>stats.maxReturnUs) stats.maxReturnUs=gap;
            }
            stats.lastReturnUs=nowUs;
            lastWriteDoneTime=m.rxTime;
            if(priming) {
                const uint64_t base=m.rxTime-uint64_t(pump.returned)*periodTicks;
                if(!primeHaveBase || int64_t(base-primeBaseHost)<0) {
                    primeBaseHost=base; primeHaveBase=true;
                }
                if(pump.returned>=depth) {
                    priming=false;
                    const uint64_t anchor=primeBaseHost+uint64_t(depth)*periodTicks;
                    IOLockLock(lock);
                    const bool active=requested && openedEpoch==playbackEpoch;
                    const Sm8750OutputSink sink=outputSink;
                    IOLockUnlock(lock);
                    if(active && sink.ready) {
                        readyNotified=true;
                        sink.ready(sink.context,anchor);
                    }
                }
            }
        }
    }
    if(gAudioMode>=3u) baldurcapture::packet(m.bytes,m.size,answer,kind);
}
void worker(void *,wait_result_t) {
    IOLog("BaldurAudio: playback worker entered (mode=%u)\n",gAudioMode);
    IOLockLock(lock);
    while (!gChannelRegistrationComplete)
        IOLockSleep(lock,&gChannelRegistrationComplete,THREAD_UNINT);
    bool registered = channel != nullptr;
    if (!registered) {
        gWorkerExited = true;
        IOLockWakeup(lock,&gWorkerExited,true);
        IOLockUnlock(lock);
        IOLog("BaldurAudio: initialization gate released, channel registered=0\n");
        return;
    }
    IOLockUnlock(lock);
    IOLog("BaldurAudio: initialization gate released, channel registered=1\n");
    nanoseconds_to_absolutetime(uint64_t(periodFrames)*1000000000ULL/48000ULL,&periodTicks);
    if(baldur_dp_audio_start(gAudioMode,channel,nullptr)) {
        uint64_t hz=0;
        nanoseconds_to_absolutetime(1000000000ULL,&hz);
        baldur_dp_audio_prepare(mach_absolute_time(),hz);
        service->setProperty("DpAudioOptIn",kOSBooleanTrue);
    }
    service->setProperty("PlaybackStartupPhase","waiting for channel up");
    const bool enablePlayback = gAudioMode >= 2u;
    const bool enableCapture = gAudioMode >= 3u;
    const bool captureResources = enableCapture ? baldurcapture::initialize(service,lock,channel,wake) : false;
    if(!enableCapture) {
        service->setProperty("CaptureStartupPhase",
                             gAudioMode==1u ? "disabled by baldur-audio=1 (probe-only)"
                                            : "disabled by baldur-audio=2 (speaker-only)");
    }
    bool spfAnnounced=false;
    uint64_t dspCheck=0, droppedSeen=0;
    Sm8750AdspHealth health={};
    for(;;) {
        Message m;
        bool has,output;
        DspLink seen;
        uint32_t epoch;
        uint64_t dropped;
        IOLockLock(lock);
        has=rx.pop(m); seen=link;
        const bool sleepingNow=sleepGuard.sleeping;
        if(!sleepingNow && sleepGuard.consumeResumeAfterSleep(enablePlayback && requested)) {
            attemptedEpoch=~0u;
        }
        output=enablePlayback && requested && !sleepingNow;
        epoch=playbackEpoch; dropped=rx.dropped+rxOversize;
        IOLockUnlock(lock);
        if(dropped!=droppedSeen) {
            droppedSeen=dropped;
            service->setProperty("AdspReceiveDropped",dropped,64);
        }
        const uint64_t now=nowMs();
        if(now>=dspCheck) { sm8750_adsp_health(&health); dspCheck=now+100; }
        const unsigned events=dsp.observe(seen,health.fatal_reports,health.fatal!=0);
        if(events&DspSession::Lost) {
            IOLog("BaldurAudio: DSP state lost (channel %s, fatal reports %u%s): graphs unwound, rebuilt on the next link\n",
                  seen.up?"up":"down",health.fatal_reports,health.fatal?", fatal now":"");
            tdmClockHeld=false; acquiringHeldClock=releasingHeldClock=false;
            idleGuard.reset();
            baldur_dp_audio_quiet(true);
            if(started) abortGraph(ArSeqErrDspDown,true);
            if(enableCapture) {
                baldurcapture::disconnect(true);
                service->setProperty("CaptureStartupPhase","waiting for the DSP to come back");
            }
            service->setProperty("PlaybackStartupPhase","waiting for the DSP to come back");
        }
        if(events&DspSession::Back) {
            IOLog("BaldurAudio: adsp_apps link up: probing SPF\n");
            gpr_spf_init(&probe,GPR_PORT_APM,0);
            probeDeadline=0; spfAnnounced=false;
            leftovers.reset();
            if(enableCapture) baldurcapture::reconnect();
            service->setProperty("PlaybackStartupPhase","probing SPF");
        }
        if(has) packet(m);
        if(!dsp.down && probe.state!=SpfReady && now>=probeDeadline) {
            if(probe.state==SpfWaiting) gpr_spf_timeout(&probe);
            uint8_t message[GPR_HEADER_BYTES];
            const unsigned bytes=gpr_spf_next(&probe,message);
            if(bytes) {
                const int result=sm8750_adsp_send(channel,message,bytes);
                if(probe.queries==1) {
                    IOLog("BaldurAudio: first SPF enqueue rc %d token %u port %#x bytes %u\n",result,probe.token,probe.port,bytes);
                    service->setProperty("PlaybackFirstSpfEnqueueResult",uint64_t(uint32_t(result)),32);
                }
                service->setProperty("PlaybackSpfQueries",probe.queries,32);
                if(result) gpr_spf_timeout(&probe);
                probeSentAt=now;
                probeDeadline=now+(result?spfPauseMs:answerMs);
            }
        }
        if(!dsp.down && !spfAnnounced && probe.state==SpfReady) {
            spfAnnounced=true;
            baldur_dp_audio_quiet(false);
            if(gAudioMode==1u) {
                const bool probeOk=ampsProbeReadOnly();
                ampsReportDiagnostics(service);
                service->setProperty("PlaybackAmplifiers",probeOk?"probe-only ok":"probe-only incomplete");
                service->setProperty("PlaybackStartupPhase","probe-only");
                IOLog("BaldurAudio: SPF ready; baldur-audio=1 read-only probe %s (transports not published)\n",
                      probeOk?"ok":"incomplete");
            } else {
                if(captureResources) service->setProperty("CaptureStartupPhase","idle");
                if(amps.probeAtOpen()) {
                    amps.probed(ampsProbe());
                    ampsReportDiagnostics(service);
                    service->setProperty("PlaybackAmplifiers",amps.ready?"ready":"probe failed; probed again at the next open");
                }
                service->setProperty("PlaybackStartupPhase","ready");
                IOLog("BaldurAudio: AudioReach transports ready (mode=%u, amplifiers %s)\n",
                      gAudioMode,amps.ready?"ready":"probed again at the next open");
            }
        }
        const bool ready=!dsp.down && spfAnnounced && enablePlayback;
        // Evaluate idle-quiesce wake BEFORE beginGraph(epoch) so attemptedEpoch is never clobbered
        // after a start attempt or while a graph is already running.
        bool preIdleResumed=false;
        uint32_t preIdleResumeCount=0;
        IOLockLock(lock);
        const bool preCaptureActive=enableCapture && baldurcapture::active();
        const bool preCaptureWanted=enableCapture && baldurcapture::wantsCaptureLocked();
        const bool preClientActive=started || requested || preCaptureActive || preCaptureWanted;
        const bool preSleepingOrWaiting=sleepGuard.sleeping || sleepGuard.waitingQuiesce;
        if(preClientActive && !preSleepingOrWaiting) {
            AudioIdleGuard::Decision preDec=idleGuard.evaluate(
                !dsp.down && spfAnnounced && gAudioMode>=2u,true,false,nowMs());
            if(preDec.action==AudioIdleGuard::Action::Resume) {
                preIdleResumed=true;
                preIdleResumeCount=idleGuard.resumes;
                if(!started) attemptedEpoch=~0u;
            }
        }
        IOLockUnlock(lock);
        if(preIdleResumed) {
            service->setProperty("AudioIdleQuiesced",kOSBooleanFalse);
            service->setProperty("AudioIdleResumes",preIdleResumeCount,32);
            IOLog("BaldurAudio: runtime idle quiesce resumed on client demand (resumes=%u)\n",preIdleResumeCount);
        }
        if(started && now>=nextTouchRotSyncMs) {
            syncTouchRotation();
            nextTouchRotSyncMs=now+500u;
        }
        if(ready && output && !started && attemptedEpoch!=epoch && !beginGraph(epoch)) {
            releasePlaybackHardware();
            failedEpoch=epoch;
            notifyStopped();
        }
        if(started) advance(now,output && openedEpoch==epoch && !dsp.down,
                            !enableCapture || !baldurcapture::commandPending(),epoch);
        if(output && !started && !ready && failedEpoch!=epoch) {
            failedEpoch=epoch;
            notifyStopped();
        }
        if(enableCapture && (probe.state==SpfReady || baldurcapture::active()))
            baldurcapture::advance(now,!started || seq.state!=ArSeqWaiting);
        publishReady(ready,ready && enableCapture && baldurcapture::usable());
        void *sleepAckRef=nullptr;
        bool sleepTimedOut=false;
        IOLockLock(lock);
        playbackActiveLocked=started;
        if(sleepGuard.waitingQuiesce) {
            sleepAckRef=sleepGuard.pollQuiesce(started,nowMs(),&sleepTimedOut);
        }
        const bool captureActive=enableCapture && baldurcapture::active();
        const bool captureWanted=enableCapture && baldurcapture::wantsCaptureLocked();
        const bool clientActive=started || requested || captureActive || captureWanted;
        const bool sleepingOrWaiting=sleepGuard.sleeping || sleepGuard.waitingQuiesce;
        AudioIdleGuard::Decision idleDecision=idleGuard.evaluate(
            !dsp.down && spfAnnounced && gAudioMode>=2u,clientActive,sleepingOrWaiting,nowMs());
        const bool idleResumed=(idleDecision.action==AudioIdleGuard::Action::Resume);
        const bool idleQuiesceNow=(idleDecision.action==AudioIdleGuard::Action::Quiesce);
        const uint32_t idleQuiesceCount=idleGuard.quiesces;
        const uint32_t idleResumeCount=idleGuard.resumes;
        IOLockUnlock(lock);
        if(idleResumed) {
            service->setProperty("AudioIdleQuiesced",kOSBooleanFalse);
            service->setProperty("AudioIdleResumes",idleResumeCount,32);
            IOLog("BaldurAudio: runtime idle quiesce resumed on client demand (resumes=%u)\n",idleResumeCount);
        }
        if(idleQuiesceNow) {
            ampsQuiesce();
            amps.probed(false);
            if(!tdmClockHeld) releasePlaybackHardware();
            ampsReportDiagnostics(service);
            service->setProperty("PlaybackAmplifiers","quiesced (idle)");
            service->setProperty("AudioIdleQuiesced",kOSBooleanTrue);
            service->setProperty("AudioIdleQuiesces",idleQuiesceCount,32);
            IOLog("BaldurAudio: runtime idle quiesce after %llu ms inactivity (quiesces=%u)\n",
                  (unsigned long long)idleGuard.timeoutMs,idleQuiesceCount);
        }
        IOLockLock(lock);
        // Run a pending new open after its previous graph has finished unwinding.
        const bool captureActiveTail=enableCapture && baldurcapture::active();
        const bool sleepingTail=sleepGuard.sleeping;
        bool needStart=(!sleepingTail && available && requested && !started && attemptedEpoch!=playbackEpoch) ||
                       (!sleepingTail && inputAvailable && !captureActiveTail && baldurcapture::needsStartLocked());
        if(!sleepAckRef && !wakeup && !rx.count && !needStart) {
            if(started || sleepGuard.waitingQuiesce || captureActiveTail || (link.up && !dsp.down && probe.state!=SpfReady)) {
                const unsigned waitMs=(started||sleepGuard.waitingQuiesce||captureActiveTail)?10:100;
                const uint64_t sleepStart=nowMs();
                uint64_t deadline;
                clock_interval_to_deadline(waitMs,kMillisecondScale,&deadline);
                IOLockSleepDeadline(lock,&wakeup,deadline,THREAD_UNINT);
                const uint64_t wokeAt=nowMs();
                if(wokeAt>sleepStart+waitMs+1500) {
                    const uint64_t slept=wokeAt-sleepStart;
                    if(commandDeadline) commandDeadline+=slept;
                    if(probeDeadline) probeDeadline+=slept;
                    for(unsigned s=0;s<AR_PUMP_MAX_SLOTS;++s)
                        if(pump.busy[s]) pump.sent_ms[s]+=uint32_t(slept);
                }
            } else if(idleDecision.nextWaitMs>0) {
                const unsigned waitMs=idleDecision.nextWaitMs>60000u?60000u:unsigned(idleDecision.nextWaitMs);
                uint64_t deadline;
                clock_interval_to_deadline(waitMs,kMillisecondScale,&deadline);
                IOLockSleepDeadline(lock,&wakeup,deadline,THREAD_UNINT);
            } else IOLockSleep(lock,&wakeup,THREAD_UNINT);
        }
        wakeup=false; IOLockUnlock(lock);
        if(sleepAckRef) {
            IOLog("BaldurAudio: S2idle quiesce %s (sleeps=%u ok=%u timeout=%u); acknowledging sleep\n",
                  sleepTimedOut?"TIMEOUT":"done",sleepGuard.sleeps,sleepGuard.quiesceOk,sleepGuard.quiesceTimeout);
            acknowledgeSleepWakeNotification(sleepAckRef);
        }
    }
}
}
extern "C" const Sm8750PcmTransport *sm8750_pcm_dsp() {
    if(!lock) return nullptr;
    IOLockLock(lock); bool ready=available||inputAvailable; IOLockUnlock(lock);
    return ready?&transport:nullptr;
}
class BaldurAudio : public IOService {
    OSDeclareDefaultStructors(BaldurAudio);
    static IOReturn sleepWakeEntry(void *,void *,UInt32 messageType,IOService *,void *messageArgument,vm_size_t) {
        if(!lock) return kIOReturnSuccess;
        auto *pmNote=static_cast<IOPowerStateChangeNotification *>(messageArgument);
        AudioPmCallbackAction act{};
        switch(messageType) {
            case kIOMessageSystemWillSleep:
                baldur_dp_audio_quiet(true);
                IOLockLock(lock);
                act=sleepGuard.onWillSleep(pmNote?pmNote->powerRef:nullptr,playbackActiveLocked,nowMs());
                if(act.kickWorker) wake();
                IOLockUnlock(lock);
                if(act.needAck && pmNote) pmNote->returnValue=AudioSleepGuard::kSleepAckUs;
                break;
            case kIOMessageSystemWillNotSleep:
            case kIOMessageSystemHasPoweredOn:
                IOLockLock(lock);
                act=sleepGuard.onWake(requested);
                if(act.kickWorker) wake();
                IOLockUnlock(lock);
                baldur_dp_audio_quiet(false);
                break;
            default:
                return kIOReturnSuccess;
        }
        if(act.staleRef) acknowledgeSleepWakeNotification(act.staleRef);
        return kIOReturnSuccess;
    }
public:
    bool start(IOService *provider) override {
        if(!IOService::start(provider)||service) return false;
        uint32_t skipLegacy=0;
        (void)PE_parse_boot_argn("baldur-skip-legacy",&skipLegacy,sizeof(skipLegacy));
        uint32_t mode=skipLegacy?0u:3u;
        uint32_t argMode=0;
        if(PE_parse_boot_argn("baldur-audio",&argMode,sizeof(argMode))) {
            mode=argMode>3u?3u:argMode;
        }
        gAudioMode=mode;
        if(gAudioMode==0u) {
            IOLog("BaldurAudio: disabled by boot-arg (baldur-skip-legacy=%u, baldur-audio=0)\n",skipLegacy);
            return false;
        }
        uint32_t atten=BALDUR_AUDIO_DEFAULT_ATTEN;
        if(PE_parse_boot_argn("baldur-audio-atten",&atten,sizeof(atten))) {
            ampsSetAttenuation(atten);
        }
        uint32_t idleQuiesceArg=0;
        (void)PE_parse_boot_argn("baldur-audio-idle-quiesce",&idleQuiesceArg,sizeof(idleQuiesceArg));
        idleGuard.enabled=(idleQuiesceArg!=0u);
        uint32_t swapArg=0;
        if(PE_parse_boot_argn("baldur-audio-swap",&swapArg,sizeof(swapArg))) {
            (void)swapState.setMode(swapArg);
        }
        uint32_t rotArg=0;
        if(PE_parse_boot_argn("baldur-audio-rotation",&rotArg,sizeof(rotArg))) {
            (void)swapState.setRotation(rotArg);
        }
        IOLog("BaldurAudio: starting mode=%u atten=%u (floor=%u) idle-quiesce=%u swap-mode=%u rot=%u\n",
              gAudioMode,ampsAttenuation(),BALDUR_AUDIO_MIN_ATTEN,idleGuard.enabled?1u:0u,
              uint32_t(swapState.mode),swapState.rotationDegrees);
        lock=IOLockAlloc(); if(!lock) return false;
        static const Sm8750AdspClient client={linkState,receive};
        service=this;
        setProperty("BaldurAudioMode",uint64_t(gAudioMode),32);
        setProperty("PlaybackAtten",uint64_t(ampsAttenuation()),32);
        setProperty("PlaybackStartupPhase","waiting for channel registration");
        setProperty("PlaybackTransportReady",kOSBooleanFalse);
        setProperty("CaptureTransportReady",kOSBooleanFalse);
        setProperty("PlaybackGainQ15",uint64_t(baldur_output_volume_q15(int(volume))),32);
        setProperty("AudioIdleQuiesce",idleGuard.enabled?"enabled (5000 ms)":"disabled (default)");
        setProperty("AudioIdleQuiesced",kOSBooleanFalse);
        setProperty("AudioIdleQuiesces",uint64_t(0),32);
        setProperty("AudioIdleResumes",uint64_t(0),32);
        publishChannelSwapProperties(swapState.effectiveSwap(),uint32_t(swapState.mode),swapState.rotationDegrees);
        registerAudioSysctls();
        thread_t th=THREAD_NULL;
        if(kernel_thread_start(worker,nullptr,&th)!=KERN_SUCCESS) {
            service=nullptr; IOLockFree(lock); lock=nullptr;
            return false;
        }
        thread_deallocate(th);
        // The contract may notify synchronously and retains registered clients for the boot.
        Sm8750AdspChannel *registered=sm8750_adsp_channel("adsp_apps",rxMaxBytes,16,0,&client,nullptr);
        if(registered) retain();
        IOLockLock(lock);
        channel=registered; gChannelRegistrationComplete=true;
        IOLockWakeup(lock,&gChannelRegistrationComplete,true);
        if(!registered) {
            while(!gWorkerExited) IOLockSleep(lock,&gWorkerExited,THREAD_UNINT);
            IOLockUnlock(lock);
            service=nullptr;
            IOLockFree(lock);
            lock=nullptr;
            return false;
        }
        IOLockUnlock(lock);
        sleepNotifier=registerSleepWakeInterest(&BaldurAudio::sleepWakeEntry,this);
        setProperty("AudioSleepGuard",sleepNotifier?"armed":"unavailable");
        return true;
    }
    IOReturn setProperties(OSObject *properties) override {
        if(IOUserClient::clientHasPrivilege(current_task(),kIOClientPrivilegeAdministrator)!=kIOReturnSuccess &&
           IOUserClient::clientHasPrivilege(current_task(),"console")!=kIOReturnSuccess) {
            return kIOReturnNotPrivileged;
        }
        OSDictionary *dict=OSDynamicCast(OSDictionary,properties);
        if(!dict) return kIOReturnBadArgument;
        bool handled=false;
        if(OSNumber *n=OSDynamicCast(OSNumber,dict->getObject("baldur-audio-channel-swap"))) {
            if(!applyChannelSwapMode(n->unsigned32BitValue(),"setProperties")) return kIOReturnBadArgument;
            handled=true;
        }
        if(OSNumber *n=OSDynamicCast(OSNumber,dict->getObject("baldur-display-rotation"))) {
            if(!applyDisplayRotation(n->unsigned32BitValue(),"setProperties")) return kIOReturnBadArgument;
            handled=true;
        }
        if(OSNumber *n=OSDynamicCast(OSNumber,dict->getObject("baldur-touch-rotation"))) {
            if(!applyDisplayRotation(n->unsigned32BitValue(),"setProperties")) return kIOReturnBadArgument;
            handled=true;
        }
        return handled?kIOReturnSuccess:IOService::setProperties(properties);
    }
    IOReturn callPlatformFunction(const OSSymbol *functionName,bool waitForFunction,
                                  void *param1,void *param2,void *param3,void *param4) override {
        if(functionName && (functionName->isEqualTo("BaldurAudioRotation") ||
                            functionName->isEqualTo("BaldurTouchRotation"))) {
            const uint32_t deg=uint32_t(reinterpret_cast<uintptr_t>(param1));
            const char *caller=static_cast<const char *>(param2);
            return applyDisplayRotation(deg,caller?caller:"platformFunction")?kIOReturnSuccess:kIOReturnBadArgument;
        }
        if(functionName && functionName->isEqualTo("BaldurDpAudioOn")) {
            const bool ok=baldur_audio_dp_on(
                static_cast<const char *>(param1),
                static_cast<const char *>(param2),
                uint32_t(reinterpret_cast<uintptr_t>(param3)));
            if(param4) *static_cast<uint32_t *>(param4)=ok?1u:0u;
            return kIOReturnSuccess;
        }
        if(functionName && functionName->isEqualTo("BaldurDpAudioOff")) {
            const bool ok=baldur_audio_dp_off(
                reinterpret_cast<uintptr_t>(param1)!=0u,
                uint32_t(reinterpret_cast<uintptr_t>(param2)));
            if(param3) *static_cast<uint32_t *>(param3)=ok?1u:0u;
            return kIOReturnSuccess;
        }
        return IOService::callPlatformFunction(functionName,waitForFunction,param1,param2,param3,param4);
    }
};
OSDefineMetaClassAndStructors(BaldurAudio,IOService)
