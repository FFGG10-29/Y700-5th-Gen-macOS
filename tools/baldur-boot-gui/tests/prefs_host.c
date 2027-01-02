// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for the boot picker's ESP preferences and opt-in SDAM2 record.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int is_va_mapped_el1(uint64_t address);
static uint32_t mmio_rd32(uint64_t address);
static void mmio_wr32(uint64_t address, uint32_t value);
#include "picker.inc"

static const char marker[] = "TB323FU-SDAM2-v1\n";
static const char *opt_in;
static char rotation[7] = "rot=1\n", system_id[7] = "sys=A\n";
static char *opened;
static int readonly = 1;

static EFI_STATUS read_file(EFI_FILE_PROTOCOL *file, UINTN *size, void *data) {
    const char *content = opened ? opened : opt_in;
    assert(file && content);
    if (*size > strlen(content)) *size = strlen(content);
    memcpy(data, content, *size);
    return EFI_SUCCESS;
}

static EFI_STATUS write_file(EFI_FILE_PROTOCOL *file, UINTN *size, void *data) {
    assert(file && opened && !readonly && *size == 6);
    memcpy(opened, data, *size);
    return EFI_SUCCESS;
}

static EFI_STATUS open_file(EFI_FILE_PROTOCOL *root, EFI_FILE_PROTOCOL **out,
                            CHAR16 *path, uint64_t mode, uint64_t attributes) {
    static EFI_FILE_PROTOCOL file = {.Read = read_file, .Write = write_file};
    assert(root && !attributes);
    if ((mode & EFI_FILE_MODE_WRITE) && readonly) return EFI_ERROR_BIT | 8;
    if (path == kRotCfgPath) opened = rotation;
    else if (path == kOsCfgPath) opened = system_id;
    else {
        assert(path == kPrefPath && mode == EFI_FILE_MODE_READ);
        if (!opt_in) return EFI_ERROR_BIT | 14;
        opened = NULL;
    }
    *out = &file;
    return EFI_SUCCESS;
}

static EFI_STATUS open_volume(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs, EFI_FILE_PROTOCOL **out) {
    static EFI_FILE_PROTOCOL root = {.Open = open_file};
    assert(fs);
    *out = &root;
    return EFI_SUCCESS;
}

static EFI_STATUS handle(EFI_HANDLE object, EFI_GUID *protocol, void **out) {
    static EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fs = {.OpenVolume = open_volume};
    static EFI_LOADED_IMAGE_PROTOCOL image = {.DeviceHandle = &fs};
    if (protocol == &gEfiLoadedImageGuid) *out = &image;
    else {
        assert(object == &fs && protocol == &gEfiSimpleFileSystemGuid);
        *out = &fs;
    }
    return EFI_SUCCESS;
}

// One bus-0 peripheral beyond the v7 APID range. Only its two preference
// bytes may be written, after verifying ownership and both identity reads.
enum { APID = 1171, OBSERVER = 0x0c4c0000 + APID * 0x20, CHANNEL = 0x0c900000 + APID * 0x200 };
static unsigned owner, writes, waits;
static uint32_t kind = 0x012e, checked = 0x012e, size_code = 4, status = 1;
static uint32_t record, pending, result;
static int lose_write, owner_read, observer_read, channel_read;

static int is_va_mapped_el1(uint64_t address) {
    assert(address && opt_in && !strcmp(opt_in, marker));
    return 1;
}

static uint32_t mmio_rd32(uint64_t address) {
    assert(opt_in && !strcmp(opt_in, marker));
    if (address == 0x0c400000) return 0x80000000;
    if (address == 0x0c400004 || address == 0x0c400008) return 2048;
    if (address >= 0x0c403000 && address < 0x0c405000) {
        if (address == 0x0c403000 + 4 * (APID - 1)) return 0x1071; /* 13-bit PPID decoy must not alias 0x071 */
        return address == 0x0c403000 + 4 * APID ? 0x071 : 0;
    }
    if (address == 0x0c42a000 + 4 * APID) {
        owner_read = 1;
        return owner;
    }
    if (address == OBSERVER + 8 || address == CHANNEL + 8) return status;
    assert(status == 1 && (address == OBSERVER + 0x18 || address == CHANNEL + 0x18));
    return result;
}

static void mmio_wr32(uint64_t address, uint32_t value) {
    if (address != OBSERVER) assert(owner_read && owner == 0);
    if (address == CHANNEL + 0x10) {
        assert(observer_read && channel_read && kind == checked && size_code == 4);
        pending = value;
        return;
    }
    assert(address == OBSERVER || address == CHANNEL);
    if (value == 0x08000041) { // EXT_READL: TYPE / SUBTYPE
        if (address == OBSERVER) observer_read = 1;
        else channel_read = 1;
        result = address == OBSERVER ? kind : checked;
    } else if (value == 0x08000441 && address == OBSERVER) {
        result = size_code;
    } else if (value == 0x08000b81 && address == OBSERVER) {
        result = record;
    } else {
        assert(address == CHANNEL && value == 0x0b81 && pending);
        if (!lose_write) record = pending;
        writes++;
        owner_read = observer_read = channel_read = 0;
        pending = 0;
    }
}

static EFI_STATUS stall(UINTN us) {
    waits++;
    assert(us == 1 && waits <= 1000);
    return EFI_SUCCESS;
}

static EFI_BOOT_SERVICES services = {.HandleProtocol = handle, .Stall = stall};
static EFI_SYSTEM_TABLE table = {.BootServices = &services};

static void check_refused(void) {
    uint32_t original = record;
    unsigned previous = writes;
    MenuPrefs prefs = load_prefs(&table, &table);
    assert(!save_prefs(&table, &table, &prefs, prefs.rot == '2' ? '1' : '2', prefs.os));
    assert(record == original && writes == previous);
}

int main(void) {
    check_refused();
    opt_in = "TB323FU-SDAM2-v1\nextra";
    check_refused();
    opt_in = "TB323FU-SDAM2-v0\n";
    check_refused();
    readonly = 0;
    MenuPrefs prefs = load_prefs(&table, &table);
    assert(save_prefs(&table, &table, &prefs, '2', 'B'));
    assert(!strcmp(rotation, "rot=2\n") && !strcmp(system_id, "sys=B\n") && !writes);

    readonly = 1;
    opt_in = marker;
    prefs = load_prefs(&table, &table);
    assert(prefs.rot == '2' && prefs.os == 'B' && !writes);
    assert(save_prefs(&table, &table, &prefs, '1', prefs.os) && record == 0x29d6);
    assert(save_prefs(&table, &table, &prefs, prefs.rot, 'A') && record == 0x2bd4);
    prefs = load_prefs(&table, &table);
    assert(prefs.rot == '1' && prefs.os == 'A');
    assert(save_prefs(&table, &table, &prefs, '1', 'A') && writes == 2);
    assert(save_prefs(&table, &table, &prefs, '2', 'A') && record == 0x2ad5);
    assert(save_prefs(&table, &table, &prefs, '2', 'B') && record == 0x28d7);

    record = 0x2ad5; // Another writer changed the cell after load.
    assert(!save_prefs(&table, &table, &prefs, '1', 'B') && writes == 4);
    record = 0xed12; // Foreign tag with matching complement.
    check_refused();
    record = 0x00d7; // Interrupted write.
    check_refused();
    record = 0;
    owner = 3;
    check_refused();
    owner = 0;
    checked = 0x022e;
    check_refused();
    kind = checked = 0x0100;
    check_refused();
    kind = checked = 0x012e;
    size_code = 3;
    check_refused();
    size_code = 4;
    status = 5;
    check_refused();
    status = 0;
    check_refused();
    assert(waits == 1000);
    status = 1;
    lose_write = 1;
    prefs = load_prefs(&table, &table);
    assert(!save_prefs(&table, &table, &prefs, '1', 'A'));
    assert(!record && writes == 5 && prefs.os == 'B' && prefs.rot == '2');
    puts("PASS picker preferences: ESP, SDAM2, readback, ownership and error handling");
    return 0;
}
