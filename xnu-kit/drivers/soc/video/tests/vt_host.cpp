// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
#include "Sm8750VideoVTContract.h"
#include <cstdio>
#include <cstring>
#include <cstdint>

static int failures;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL:%s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

static void decoderCreation()
{
    using namespace vtwire;
    uint8_t b[256] = {};
    Writer w(b, sizeof b);
    uint8_t uuid[16] = {};
    w.header(cc("decs"), FlagRequest, uuid, 9);
    w.s32(cc(",cod"), int32_t(cc("avc1")));
    CHECK(w.ok());
    Header h;
    CHECK(header(b, w.size(), h) && h.type == cc("decs") && h.flags == FlagRequest && h.request == 9);
    int32_t codec = 0;
    CHECK(paramS32(b, w.size(), cc(",cod"), codec));
    CHECK(uint32_t(codec) == cc("avc1"));
}

static void copyDbuf()
{
    using namespace sm8750video;
    using namespace vtwire;
    constexpr uint64_t a = 0x0123456789abcdef, b = 0x0123456789abcdee;
    constexpr uint64_t request = 0x1122334455667788;
    const uint8_t uuid[16] = {0x80, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                              0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    stream::Ledger frames;
    stream::Guest guest;
    vtcontract::DbufWorker worker;
    vtcontract::WorkerInput inputs[stream::Credits];
    struct Raw { bool active = false; uint32_t surfaceID = 0; } raws[2];
    CHECK(frames.accept(a) && frames.accept(b));
    // Host Dbuf requests still need a nonzero ID to match the guest's reply.
    CHECK(!guest.begin(0, cc("Dbuf"), 0));
    uint64_t nextId = request - 2;
    for (unsigned slot = 0; slot < 2; ++slot) {
        const auto pick = worker.prefetch(frames, inputs, nextId);
        const uint64_t id = request - 2 + slot;
        CHECK(pick.action == vtcontract::DbufAction::Prefetch && pick.token == (slot ? b : a));
        CHECK(pick.request == id && guest.begin(id, cc("Dbuf"), 0));
        CHECK(guest.reply(id, cc("Dbuf")));
        CHECK(worker.consume(frames, guest, nullptr, raws) == vtcontract::DbufReply::PrefetchRefused);
        guest.clear();
        CHECK(frames.submit(pick.token, slot));
    }
    native::Frame frame;
    frame.token = b;
    frame.index = 1;
    const auto choice = worker.output(frames, frame, false, nextId);
    CHECK(choice.action == vtcontract::DbufAction::Copy && choice.token == b);
    CHECK(choice.request == request && guest.begin(choice.request, cc("Dbuf"), 1));
    CHECK(!guest.reply(request - 1, cc("Dbuf")));

    uint8_t bytes[128] = {};
    Writer writer(bytes, sizeof bytes);
    vtcontract::writeDbuf(writer, uuid, choice.request, choice.token);
    const uint8_t expected[] = {
        0, 0, 0, 48, 'v', 't', 'p', 'v', 'D', 'b', 'u', 'f', 0, 0, 0, 2,
        0x80, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 24, 'p', 'a', 'r', 'a', ',', 'f', 'r', 'm', '=', 's', '6', '4',
        0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xee,
    };
    CHECK(writer.ok() && writer.size() == sizeof expected && !std::memcmp(bytes, expected, sizeof expected));
    Header headerValue;
    int64_t token = 0;
    CHECK(header(bytes, writer.size(), headerValue) && headerValue.type == cc("Dbuf") &&
          headerValue.flags == FlagHostRequest && headerValue.request == request &&
          !std::memcmp(headerValue.uuid, uuid, sizeof uuid));
    CHECK(paramS64(bytes, writer.size(), cc(",frm"), token) && uint64_t(token) == b);
    CHECK(guest.reply(headerValue.request, headerValue.type));
    CHECK(worker.consume(frames, guest, nullptr, raws) == vtcontract::DbufReply::CopyRefused);
}

int main()
{
    decoderCreation();
    copyDbuf();
    if (failures) return 1;
    std::puts("Sm8750Video VT host tests: 2 wire cases passed (decs, reordered copy Dbuf)");
    return 0;
}
