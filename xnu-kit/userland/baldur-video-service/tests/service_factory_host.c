// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test for BaldurVideoService.c compiled directly on Linux/macOS under ASan + UBSan.
// Verifies codec -> paravirtualized DecoderID routing, CFString + CFDictionary lifecycle (zero leaks),
// null-output and allocation-failure handling, and unknown-codec rejection.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Minimal host stubs for CoreFoundation / CoreMedia / VideoToolbox types used by BaldurVideoService.c.
typedef const void *CFTypeRef;
typedef const struct MockCFAllocator *CFAllocatorRef;
typedef struct MockCFString *CFStringRef;
typedef struct MockCFDictionary *CFDictionaryRef;
typedef uint32_t CFStringEncoding;
typedef uint32_t CMVideoCodecType;
typedef int32_t OSStatus;

typedef struct {
    int dummy;
} CFDictionaryKeyCallBacks;

typedef struct {
    int dummy;
} CFDictionaryValueCallBacks;

static const CFDictionaryKeyCallBacks kCFTypeDictionaryKeyCallBacks = {1};
static const CFDictionaryValueCallBacks kCFTypeDictionaryValueCallBacks = {2};

enum {
    kCFStringEncodingUTF8 = 0x08000100u,
    kVTParameterErr = -12902,
    kVTAllocationFailedErr = -12904,
    kVTCouldNotFindVideoDecoderErr = -12906,
};

enum {
    MOCK_TAG_STRING = 0x53545231u,
    MOCK_TAG_DICT = 0x44494331u,
};

struct MockCFString {
    uint32_t tag;
    int refcount;
    CFAllocatorRef allocator;
    char *text;
};

struct MockCFDictionary {
    uint32_t tag;
    int refcount;
    CFAllocatorRef allocator;
    const void *key;
    struct MockCFString *value;
};

static struct MockCFString g_decoder_id_key_obj = {MOCK_TAG_STRING, 1, NULL, (char *)"DecoderID"};
const CFStringRef kVTVideoDecoderSpecification_DecoderID = &g_decoder_id_key_obj;

static bool g_fail_string_create = false;
static bool g_fail_dict_create = false;
static int g_live_strings = 0;
static int g_live_dicts = 0;
static int g_vt_calls = 0;
static CMVideoCodecType g_last_codec = 0;
static CFAllocatorRef g_last_allocator = NULL;
static char g_last_decoder_id[128];
static OSStatus g_next_vt_status = 0;
static int g_fake_decoder_obj = 0x56444543;

static CFStringRef CFStringCreateWithCString(CFAllocatorRef allocator,
                                             const char *cStr,
                                             CFStringEncoding encoding)
{
    assert(cStr != NULL);
    assert(encoding == kCFStringEncodingUTF8);
    if (g_fail_string_create) {
        return NULL;
    }
    struct MockCFString *s = (struct MockCFString *)calloc(1, sizeof(*s));
    assert(s != NULL);
    size_t len = strlen(cStr);
    s->text = (char *)malloc(len + 1);
    assert(s->text != NULL);
    memcpy(s->text, cStr, len + 1);
    s->tag = MOCK_TAG_STRING;
    s->refcount = 1;
    s->allocator = allocator;
    g_live_strings++;
    return s;
}

static CFDictionaryRef CFDictionaryCreate(CFAllocatorRef allocator,
                                          const void **keys,
                                          const void **values,
                                          intptr_t numValues,
                                          const CFDictionaryKeyCallBacks *keyCallBacks,
                                          const CFDictionaryValueCallBacks *valueCallBacks)
{
    assert(numValues == 1);
    assert(keys != NULL && values != NULL);
    assert(keyCallBacks == &kCFTypeDictionaryKeyCallBacks);
    assert(valueCallBacks == &kCFTypeDictionaryValueCallBacks);
    if (g_fail_dict_create) {
        return NULL;
    }
    struct MockCFString *val = (struct MockCFString *)values[0];
    assert(val != NULL && val->tag == MOCK_TAG_STRING && val->refcount >= 1);
    val->refcount++;
    struct MockCFDictionary *d = (struct MockCFDictionary *)calloc(1, sizeof(*d));
    assert(d != NULL);
    d->tag = MOCK_TAG_DICT;
    d->refcount = 1;
    d->allocator = allocator;
    d->key = keys[0];
    d->value = val;
    g_live_dicts++;
    return d;
}

static void CFRelease(CFTypeRef cf)
{
    assert(cf != NULL);
    const uint32_t tag = *(const uint32_t *)cf;
    if (tag == MOCK_TAG_STRING) {
        struct MockCFString *s = (struct MockCFString *)cf;
        assert(s->refcount >= 1);
        if (--s->refcount == 0) {
            free(s->text);
            free(s);
            g_live_strings--;
        }
        return;
    }
    assert(tag == MOCK_TAG_DICT);
    struct MockCFDictionary *d = (struct MockCFDictionary *)cf;
    assert(d->refcount == 1);
    d->refcount = 0;
    CFRelease(d->value);
    free(d);
    g_live_dicts--;
}

OSStatus VTSelectAndCreateVideoDecoderInstance(CMVideoCodecType codec,
                                               CFAllocatorRef allocator,
                                               CFDictionaryRef specification,
                                               CFTypeRef *decoder)
{
    assert(specification != NULL && specification->tag == MOCK_TAG_DICT);
    assert(specification->key == kVTVideoDecoderSpecification_DecoderID);
    assert(specification->allocator == allocator);
    assert(specification->value != NULL && specification->value->tag == MOCK_TAG_STRING);
    assert(specification->value->refcount >= 1);
    assert(decoder != NULL);
    g_vt_calls++;
    g_last_codec = codec;
    g_last_allocator = allocator;
    snprintf(g_last_decoder_id, sizeof(g_last_decoder_id), "%s", specification->value->text);
    if (g_next_vt_status == 0) {
        *decoder = &g_fake_decoder_obj;
    } else {
        *decoder = NULL;
    }
    return g_next_vt_status;
}

// Include production implementation directly for host testing.
#define BALDUR_VIDEO_SERVICE_HOST_TEST 1
#include "../BaldurVideoService.c"

int main(void)
{
    const CFAllocatorRef fake_alloc = (CFAllocatorRef)(uintptr_t)0x1234;
    const struct {
        CMVideoCodecType fourcc;
        const char *expected_id;
    } cases[] = {
        {BALDUR_FOURCC('a', 'v', 'c', '1'), "paravirtualized:org.baldur.sm8750video.decoder.avc"},
        {BALDUR_FOURCC('h', 'v', 'c', '1'), "paravirtualized:org.baldur.sm8750video.decoder.hevc"},
        {BALDUR_FOURCC('v', 'p', '0', '9'), "paravirtualized:org.baldur.sm8750video.decoder.vp9"},
        {BALDUR_FOURCC('a', 'v', '0', '1'), "paravirtualized:org.baldur.sm8750video.decoder.av1"},
    };

    // 1. All four codecs forward exact paravirtualized DecoderID and release CFString + CFDictionary.
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        CFTypeRef out = NULL;
        g_next_vt_status = 0;
        g_last_decoder_id[0] = '\0';
        const int prev_calls = g_vt_calls;
        OSStatus st = BaldurVideoServiceCreateInstance(cases[i].fourcc, fake_alloc, &out);
        assert(st == 0);
        assert(out == &g_fake_decoder_obj);
        assert(g_vt_calls == prev_calls + 1);
        assert(g_last_codec == cases[i].fourcc);
        assert(g_last_allocator == fake_alloc);
        assert(strcmp(g_last_decoder_id, cases[i].expected_id) == 0);
        assert(g_live_strings == 0);
        assert(g_live_dicts == 0);
    }

    // 2. When driver is absent, VideoToolbox error propagates and decoder stays NULL.
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        CFTypeRef out = &g_fake_decoder_obj;
        g_next_vt_status = kVTCouldNotFindVideoDecoderErr;
        OSStatus st = BaldurVideoServiceCreateInstance(cases[i].fourcc, NULL, &out);
        assert(st == kVTCouldNotFindVideoDecoderErr);
        assert(out == NULL);
        assert(g_live_strings == 0);
        assert(g_live_dicts == 0);
    }

    // 3. Unsupported codecs return kVTCouldNotFindVideoDecoderErr without allocating or calling VT.
    const CMVideoCodecType unsupported[] = {
        BALDUR_FOURCC('a', 'p', '4', 'h'),
        BALDUR_FOURCC('m', 'p', '4', 'v'),
        BALDUR_FOURCC('v', 'p', '0', '8'),
        0u,
    };
    for (size_t i = 0; i < sizeof(unsupported) / sizeof(unsupported[0]); ++i) {
        CFTypeRef out = NULL;
        const int prev_calls = g_vt_calls;
        OSStatus st = BaldurVideoServiceCreateInstance(unsupported[i], fake_alloc, &out);
        assert(st == kVTCouldNotFindVideoDecoderErr);
        assert(out == NULL);
        assert(g_vt_calls == prev_calls);
        assert(g_live_strings == 0);
        assert(g_live_dicts == 0);
    }

    // 4. CFStringCreateWithCString failure returns kVTAllocationFailedErr cleanly.
    {
        CFTypeRef out = NULL;
        const int prev_calls = g_vt_calls;
        g_fail_string_create = true;
        OSStatus st = BaldurVideoServiceCreateInstance(BALDUR_FOURCC('a', 'v', 'c', '1'), fake_alloc, &out);
        g_fail_string_create = false;
        assert(st == kVTAllocationFailedErr);
        assert(out == NULL);
        assert(g_vt_calls == prev_calls);
        assert(g_live_strings == 0);
        assert(g_live_dicts == 0);
    }

    // 5. CFDictionaryCreate failure releases decoder_id and returns kVTAllocationFailedErr cleanly.
    {
        CFTypeRef out = NULL;
        const int prev_calls = g_vt_calls;
        g_fail_dict_create = true;
        OSStatus st = BaldurVideoServiceCreateInstance(BALDUR_FOURCC('a', 'v', 'c', '1'), fake_alloc, &out);
        g_fail_dict_create = false;
        assert(st == kVTAllocationFailedErr);
        assert(out == NULL);
        assert(g_vt_calls == prev_calls);
        assert(g_live_strings == 0);
        assert(g_live_dicts == 0);
    }

    // 6. NULL decoder output pointer returns kVTParameterErr without invoking VideoToolbox.
    {
        const int prev_calls = g_vt_calls;
        OSStatus st = BaldurVideoServiceCreateInstance(BALDUR_FOURCC('h', 'v', 'c', '1'), fake_alloc, NULL);
        assert(st == kVTParameterErr);
        assert(g_vt_calls == prev_calls);
        assert(g_live_strings == 0);
        assert(g_live_dicts == 0);
    }

    printf("service_factory_host: all %zu codec + lifecycle/error-path checks PASS\n",
           sizeof(cases) / sizeof(cases[0]));
    return 0;
}
