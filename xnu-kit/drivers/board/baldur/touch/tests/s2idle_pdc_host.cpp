// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan test compiling the exact XNU kernel header osfmk/arm64/baldur_touch_dt2w.h
// extracted from local/baldur-s2idle-touch-dt2w.patch, plus SM8850 PDC pin 104 -> INTID 647 check.
#include "baldur_touch_dt2w.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>

namespace {

// SM8850 qcom,pdc-ranges entry <0x62 0x261 0x20> (pins 98..129 -> SPI 609..640).
constexpr uint32_t sm8850PdcPinToIntid(uint32_t pin)
{
    if (pin >= 98u && pin < 98u + 32u) return 609u + (pin - 98u) + 32u;
    return 0u;
}

void setChecksum(uint8_t frame[BALDUR_NT_FRAME_BYTES])
{
    uint8_t sum = 0u;
    for (unsigned i = 0u; i < BALDUR_NT_FRAME_BYTES - 1u; ++i)
        sum = uint8_t(sum + frame[i]);
    frame[BALDUR_NT_FRAME_BYTES - 1u] = uint8_t(-sum);
}

}  // namespace

int main()
{
    // 1. SM8850 kaanapali_pdc_map { 158, 104 } -> INTID 647 (Hall { 65, 107 } -> INTID 650).
    static_assert(BALDUR_NT_IRQ_GPIO == 158u);
    static_assert(sm8850PdcPinToIntid(104u) == 647u);
    static_assert(sm8850PdcPinToIntid(107u) == 650u);

    // 2. SPI pin direction readiness (GPIO48 MISO in, GPIO49..51 MOSI/CLK/CS out).
    const uint32_t misoOk = 0u;                      // mux=0, oe=0
    const uint32_t outOk = (1u << 9);                // mux=0, oe=1
    const uint32_t egpioOk = (1u << 9) | (1u << 11) | (1u << 12);
    const uint32_t egpioDisabled = (1u << 9) | (1u << 11);
    const uint32_t badMux = (1u << 2) | (1u << 9);

    assert(baldur_nt_spi_pins_ready(misoOk, outOk, outOk, egpioOk));
    assert(!baldur_nt_spi_pins_ready(outOk, outOk, outOk, outOk));         // MISO must be input
    assert(!baldur_nt_spi_pins_ready(misoOk, misoOk, outOk, outOk));       // MOSI must be output
    assert(!baldur_nt_spi_pins_ready(misoOk, outOk, badMux, outOk));       // non-GPIO mux rejected
    assert(!baldur_nt_spi_pins_ready(misoOk, outOk, outOk, egpioDisabled)); // EGPIO present without enable

    // 3. Gesture packet classifier parity with NT36536 0x13 protocol.
    uint8_t frame[BALDUR_NT_FRAME_BYTES]{};
    uint8_t gid = 0xffu;

    frame[0] = uint8_t(BALDUR_NT_GID_DOUBLE_CLICK << 3);
    setChecksum(frame);
    assert(baldur_nt_classify_gesture(frame, sizeof(frame), &gid) == BALDUR_NT_GESTURE_DOUBLE_TAP);
    assert(gid == BALDUR_NT_GID_DOUBLE_CLICK);

    memset(frame, 0, sizeof(frame));
    frame[0] = uint8_t(BALDUR_NT_GID_EXTENDED << 3);
    frame[1] = BALDUR_NT_EXT_SUBCMD;
    frame[2] = BALDUR_NT_GID_DOUBLE_CLICK;
    setChecksum(frame);
    assert(baldur_nt_classify_gesture(frame, sizeof(frame), &gid) == BALDUR_NT_GESTURE_DOUBLE_TAP);
    assert(gid == BALDUR_NT_GID_DOUBLE_CLICK);

    frame[2] = 0x12u;
    setChecksum(frame);
    assert(baldur_nt_classify_gesture(frame, sizeof(frame), &gid) == BALDUR_NT_GESTURE_OTHER);
    assert(gid == 0x12u);

    frame[0] ^= 0x04u;
    assert(baldur_nt_classify_gesture(frame, sizeof(frame), &gid) == BALDUR_NT_GESTURE_BAD_CHECKSUM);

    memset(frame, BALDUR_NT_RECOVERY_BYTE, 6);
    setChecksum(frame);
    assert(baldur_nt_classify_gesture(frame, sizeof(frame), &gid) == BALDUR_NT_GESTURE_RECOVERY);

    // 4. Per-suspend IRQ storm guard trips at BALDUR_NT_STORM_LIMIT (32) consecutive ignored IRQs.
    struct baldur_nt_storm st = {0u, false};
    for (unsigned i = 0u; i < BALDUR_NT_STORM_LIMIT - 1u; ++i) {
        assert(!baldur_nt_storm_record(&st, BALDUR_NT_GESTURE_BAD_CHECKSUM));
    }
    // A valid double tap resets the streak.
    assert(!baldur_nt_storm_record(&st, BALDUR_NT_GESTURE_DOUBLE_TAP));
    assert(st.ignored_streak == 0u && !st.tripped);

    for (unsigned i = 0u; i < BALDUR_NT_STORM_LIMIT - 1u; ++i) {
        assert(!baldur_nt_storm_record(&st, BALDUR_NT_GESTURE_OTHER));
    }
    assert(baldur_nt_storm_record(&st, BALDUR_NT_GESTURE_OTHER));
    assert(st.tripped);
    return 0;
}
