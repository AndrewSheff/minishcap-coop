/*
 * port_save.c — File-backed EEPROM emulation + multi-profile support.
 *
 * The GBA Minish Cap uses 8 KB EEPROM (1024 blocks of 8 bytes).
 * This module stores it in `tmc.sav` (the default profile) or
 * `tmc_<name>.sav` (named profile) next to the executable.
 *
 * On-disk format (mGBA-compatible)
 * --------------------------------
 * Files are stored in the byte order mGBA/VBA-M use for EEPROM saves:
 * each 8-byte block holds its 64-bit unit in wire-transmission order,
 * which is byte-reversed relative to the game's RAM buffer (the GBA
 * driver in src/eeprom.c shifts units out data[3]→data[0], MSB-first).
 * In memory we keep game-RAM order so the BIOS shims stay straight
 * memcpys; blocks are reversed on load/flush. A Minish Cap .sav from
 * mGBA drops in directly and vice versa. Legacy port saves (RAM order
 * on disk) are detected by the save signature and migrated once, with
 * the original kept as <name>.sav.bak.
 *
 * Profile model
 * -------------
 * A *profile* is one named save file. The active profile's filename is
 * persisted in config.json so it sticks across launches. The first run
 * uses `tmc.sav` for backwards compatibility with existing installs.
 *
 * Switching the active profile mid-game is allowed: the next time the
 * game reads EEPROM (e.g. when the user returns to the file-select
 * screen) it will see the new profile's data. The current in-memory
 * `gSave` does NOT auto-reload — players who want to be loading from
 * the new profile should return to title and pick a save slot.
 *
 * Implements the four EEPROM BIOS functions:
 *   EEPROMConfigure(u16 type)
 *   EEPROMRead(u16 block, u16* dest)
 *   EEPROMWrite0_8k_Check(u16 block, const u16* src)
 *   EEPROMCompare(u16 block, const u16* src)
 *
 * Plus a small profile-management API consumed by port_debug_menu.cpp.
 */

#include "port_types.h"
#include "port_save.h"
#include "region.h"
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define EEPROM_SIZE 8192                           /* 8 KB */
#define EEPROM_BLOCK 8                             /* 8 bytes per block */
#define EEPROM_BLOCKS (EEPROM_SIZE / EEPROM_BLOCK) /* 1024 */
#define DEFAULT_SAVE_FILENAME "tmc.sav"
#define SAVE_FILENAME_MAX 64

static u8 sEeprom[EEPROM_SIZE];
static int sEepromDirty = 0; /* set on write, cleared on flush */
/* >0 while inside a game save transaction (HandleSaveInProgress). Block
 * writes inside a transaction only mark dirty; the single atomic flush
 * happens at Port_Save_EndTransaction(). Outside a transaction (boot-time
 * InitSaveData, status repair) writes keep the old flush-immediately
 * behavior. */
static int sSaveTxnDepth = 0;
/* 1 after a failed flush, reset on success — so a persistent ENOSPC/EIO
 * logs once per failure burst instead of once per write. */
static int sFlushFailedLast = 0;
static int sEepromInited = 0;
/* Existing malformed/wrong-region files are readable only as an unavailable
 * EEPROM. Never let InitSaveData turn them into a fresh save implicitly. The
 * user can still explicitly clear/switch the profile through the existing UI. */
static int sEepromWriteBlocked = 0;
static char sActivePath[SAVE_FILENAME_MAX] = DEFAULT_SAVE_FILENAME;
/* 1 once the user has explicitly chosen a named profile (config.json), so the
 * per-region default below must NOT override their choice. 0 in the default
 * case, where the multi-region build isolates each region into its own file. */
static int sExplicitProfile = 0;

/* The save file itself is replaced on commit. Lock a stable sibling for
 * the lifetime of the loaded profile, including reads and crash recovery.
 * Never unlink this file: another process could still hold its inode. */
#ifdef _WIN32
typedef HANDLE ProfileLock;
#define NO_LOCK INVALID_HANDLE_VALUE
#else
typedef int ProfileLock;
#define NO_LOCK (-1)
#endif
static ProfileLock sProfileLock = NO_LOCK;
static int sProfileBusy;

static ProfileLock LockProfile(const char* name) {
    char path[SAVE_FILENAME_MAX + 8];
    snprintf(path, sizeof(path), ".%s.lock", name);
#ifdef _WIN32
    return CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_HIDDEN, NULL);
#else
    int fd = open(path, O_CREAT | O_RDWR, 0600);
    if (fd < 0)
        return NO_LOCK;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return NO_LOCK;
    }
    return fd;
#endif
}

static void UnlockProfile(ProfileLock lock) {
    if (lock == NO_LOCK)
        return;
#ifdef _WIN32
    CloseHandle(lock);
#else
    close(lock);
#endif
}

int Port_Save_ProfileBusy(void) {
    return sProfileBusy;
}

/* ---- On-disk byte order -------------------------------------------------- */

/* First 8-byte block of every initialized TMC save ("AGBZELDA:..."), in
 * game-RAM order and in on-disk (mGBA wire) order. Same in all regions. */
#define EEPROM_SIG_RAM "AGBZELDA"
/* Full 0x20-byte signature record (src/save.c sSignatureLong); USA vs EU/JP. */
#define EEPROM_SIGNATURE_USA "AGBZELDA:THE MINISH CAP:ZELDA 5"
#define EEPROM_SIGNATURE_EU_JP "AGBZELDA:THE MINISH CAP:ZELDA 3"

/* Reverse each 8-byte block in place: converts between game-RAM order
 * (in-memory) and mGBA/VBA-M wire order (on-disk). Involution: applying
 * it twice is the identity, so blank 0xFF images are unaffected. */
static void ReverseEepromBlocks(u8* buf) {
    for (int b = 0; b < EEPROM_SIZE; b += EEPROM_BLOCK) {
        for (int i = 0; i < EEPROM_BLOCK / 2; i++) {
            u8 t = buf[b + i];
            buf[b + i] = buf[b + EEPROM_BLOCK - 1 - i];
            buf[b + EEPROM_BLOCK - 1 - i] = t;
        }
    }
}

/* ---- Image classification ------------------------------------------------
 * Decide what a candidate 8 KiB image is BEFORE the game sees it, so a file we
 * can't prove is ours (short, oversized, garbage, another region's save) is
 * never handed to InitSaveData as "blank" and then overwritten. */

static int BufferIsAll(const u8* data, size_t size, u8 value) {
    for (size_t i = 0; i < size; ++i)
        if (data[i] != value)
            return 0;
    return 1;
}

/* 1 = USA signature, 2 = EU/JP signature, 0 = neither. */
static int EepromSignatureKindAt(const u8* ramImage, u32 offset) {
    if (memcmp(ramImage + offset, EEPROM_SIGNATURE_USA, 0x20) == 0)
        return 1;
    if (memcmp(ramImage + offset, EEPROM_SIGNATURE_EU_JP, 0x20) == 0)
        return 2;
    return 0;
}

static u16 ReadU16LE(const u8* data) {
    return (u16)((u16)data[0] | ((u16)data[1] << 8));
}

static u32 ReadU32LE(const u8* data) {
    return (u32)data[0] | ((u32)data[1] << 8) | ((u32)data[2] << 16) | ((u32)data[3] << 24);
}

/* Mirrors src/save.c CalculateChecksum over a byte image. */
static u16 CalculateImageChecksum(const u8* data, u32 size) {
    u32 checksum = 0;
    while (size != 0) {
        checksum += ReadU16LE(data) ^ size;
        data += 2;
        size -= 2;
    }
    return (u16)checksum;
}

/* 1 when the SaveFileStatus copy at statusBytes is an 'MCZ3' record whose
 * checksum covers data (src/save.c VerifyChecksum). */
static int StatusChecksumCoversData(const u8* statusBytes, const u8* data, u32 dataSize) {
    const u16 checksum1 = ReadU16LE(statusBytes);
    const u16 checksum2 = ReadU16LE(statusBytes + 2);
    if (ReadU32LE(statusBytes + 4) != (u32)'MCZ3' || checksum2 != (u16)(-checksum1))
        return 0;
    u16 expected = CalculateImageChecksum(statusBytes + 4, 4);
    expected = (u16)(expected + CalculateImageChecksum(data, dataSize));
    return checksum1 == expected;
}

/* A record is valid when either of its two SaveFileStatus copies is an
 * untouched/deleted marker or an 'MCZ3' status whose checksum covers the data
 * (src/save.c ReadSaveFileStatus + VerifyChecksum). */
static int EepromStatusValidForData(const u8* ramImage, u32 statusOffset, u32 dataOffset, u32 dataSize) {
    for (unsigned copy = 0; copy < 2; ++copy) {
        const u8* statusBytes = ramImage + statusOffset + copy * 8u;
        const u16 checksum1 = ReadU16LE(statusBytes);
        const u16 checksum2 = ReadU16LE(statusBytes + 2);
        const u32 status = ReadU32LE(statusBytes + 4);
        if ((status == (u32)'TINI' || status == (u32)'FleD') && checksum1 == 0xFFFF && checksum2 == 0xFFFF)
            return 1;
        if (StatusChecksumCoversData(statusBytes, ramImage + dataOffset, dataSize))
            return 1;
    }
    return 0;
}

/* ---- SaveFile flag-layout migration ----------------------------------------
 * PC builds <= v0.9.0 lacked KinstoneSave's tail pad, so flags..dungeonWarps
 * (0x25B..0x48A) sat one byte before their retail offsets and 0x48B was
 * padding. Byte 0x4FF of a slot (last byte of filler4ac) == 1 stamps the
 * retail layout; src/save.c WriteSaveFile sets it on every save. */
#define SAVE_SLOT_SIZE 0x500u
#define SAVE_LAYOUT_STAMP_OFFSET 0x4FFu
#define SAVE_LAYOUT_STAMP_RETAIL 0x01u
#define SAVE_OLD_FLAGS 0x25Bu    /* retail: padding */
#define SAVE_RETAIL_FLAGS 0x25Cu
#define SAVE_OLD_PADDING 0x48Bu  /* retail: dungeonWarps[15] */
#define SAVE_FLAG_START 0x13u    /* include/flags.h; global flags match in every region */
#define SAVE_FLAG_OUTDOOR 0x49u

static int SlotFlag(const u8* data, u32 flagsOffset, u32 flag) {
    return (data[flagsOffset + flag / 8] >> (flag % 8)) & 1;
}

/* Unstamped slots come from retail/emulators or from PC builds <= v0.9.0.
 * Tell them apart by content (checked against real mGBA and old PC saves):
 *  - Neither layout writes its padding byte, and the old layout keeps
 *    flags[0] (the dungeon-clear flags) in the retail padding byte 0x25B.
 *  - Every in-game save has START (the pause menu is enabled with it) and,
 *    once Link leaves his house, OUTDOOR. Read at the wrong offset a flag
 *    shows the ordinal 8 away (Gleerok defeated / bean thrown for START,
 *    Goron restock 4 / game beaten for OUTDOOR), all set later in the game.
 * A slot without START has no progress for the shift to move. */
static int SlotHasLegacyFlagLayout(const u8* data) {
    if (data[SAVE_OLD_PADDING] != 0)
        return 0;
    if (data[SAVE_OLD_FLAGS] != 0)
        return 1;
    if (!SlotFlag(data, SAVE_OLD_FLAGS, SAVE_FLAG_START))
        return 0;
    return !SlotFlag(data, SAVE_RETAIL_FLAGS, SAVE_FLAG_START) ||
           (SlotFlag(data, SAVE_OLD_FLAGS, SAVE_FLAG_OUTDOOR) && !SlotFlag(data, SAVE_RETAIL_FLAGS, SAVE_FLAG_OUTDOOR));
}

/* Shift one unstamped, checksum-valid slot copy in the old layout (every
 * unstamped copy when force) to the retail layout and refresh every status
 * copy that validated the old bytes. 1 when shifted. */
static int MigrateSlotFlagLayout(u8* ramImage, u32 statusOffset, u32 dataOffset, int force) {
    u8* data = ramImage + dataOffset;
    unsigned validMask = 0;
    for (unsigned copy = 0; copy < 2; ++copy)
        if (StatusChecksumCoversData(ramImage + statusOffset + copy * 8u, data, SAVE_SLOT_SIZE))
            validMask |= 1u << copy;
    if (validMask == 0 || data[SAVE_LAYOUT_STAMP_OFFSET] == SAVE_LAYOUT_STAMP_RETAIL ||
        !(force || SlotHasLegacyFlagLayout(data)))
        return 0;
    memmove(data + SAVE_RETAIL_FLAGS, data + SAVE_OLD_FLAGS, SAVE_OLD_PADDING - SAVE_OLD_FLAGS);
    data[SAVE_OLD_FLAGS] = 0;
    data[SAVE_LAYOUT_STAMP_OFFSET] = SAVE_LAYOUT_STAMP_RETAIL;
    for (unsigned copy = 0; copy < 2; ++copy) {
        if (!(validMask & (1u << copy)))
            continue;
        u8* statusBytes = ramImage + statusOffset + copy * 8u;
        u16 checksum = CalculateImageChecksum(statusBytes + 4, 4);
        checksum = (u16)(checksum + CalculateImageChecksum(data, SAVE_SLOT_SIZE));
        statusBytes[0] = (u8)checksum;
        statusBytes[1] = (u8)(checksum >> 8);
        statusBytes[2] = (u8)(-checksum);
        statusBytes[3] = (u8)((u16)(-checksum) >> 8);
    }
    return 1;
}

/* Migrate all 3 slots (both EEPROM copies each; src/save.c
 * gSaveFileEEPROMAddresses). Returns the number of copies shifted. */
static int MigrateEepromFlagLayout(u8* ramImage, int force) {
    int shifted = 0;
    for (u32 slot = 0; slot < 3; ++slot) {
        shifted += MigrateSlotFlagLayout(ramImage, 0x30 + slot * 0x10, 0x80 + slot * SAVE_SLOT_SIZE, force);
        shifted += MigrateSlotFlagLayout(ramImage, 0x1030 + slot * 0x10, 0x1080 + slot * SAVE_SLOT_SIZE, force);
    }
    return shifted;
}

/* Number of save records (3 slots, header, misc) with at least one valid
 * status+data copy. Rows mirror src/save.c gSaveFileEEPROMAddresses. Retail
 * reads each record independently, so one damaged slot must not hide the
 * others. */
static unsigned EepromValidRecordCount(const u8* ramImage) {
    static const struct {
        u16 size, status1, status2, data1, data2;
    } records[] = {
        { 0x500, 0x30, 0x1030, 0x80, 0x1080 },
        { 0x500, 0x40, 0x1040, 0x580, 0x1580 },
        { 0x500, 0x50, 0x1050, 0xA80, 0x1A80 },
        { 0x10, 0x20, 0x1020, 0x70, 0x1070 },
        { 0x20, 0x60, 0x1060, 0xF80, 0x1F80 },
    };
    unsigned validCount = 0;
    for (size_t i = 0; i < sizeof(records) / sizeof(records[0]); ++i) {
        if (EepromStatusValidForData(ramImage, records[i].status1, records[i].data1, records[i].size) ||
            EepromStatusValidForData(ramImage, records[i].status2, records[i].data2, records[i].size))
            ++validCount;
    }
    return validCount;
}

typedef enum {
    EEPROM_IMAGE_INVALID = 0,
    EEPROM_IMAGE_BLANK,
    EEPROM_IMAGE_ACTIVE_REGION,
    EEPROM_IMAGE_OTHER_REGION,
} EepromImageClass;

static EepromImageClass ClassifyRamEepromImage(const u8* ramImage) {
    const int signature1 = EepromSignatureKindAt(ramImage, 0);
    const int signature2 = EepromSignatureKindAt(ramImage, 0x1000);
    const int activeSignature = (REGION_IS_EU || REGION_IS_JP) ? 2 : 1;

    if (BufferIsAll(ramImage, EEPROM_SIZE, 0xFF))
        return EEPROM_IMAGE_BLANK;
    /* Two recognized but different region signatures cannot be repaired
     * automatically: choosing either one would overwrite the other copy. */
    if (signature1 != 0 && signature2 != 0 && signature1 != signature2)
        return EEPROM_IMAGE_INVALID;
    if (signature1 == activeSignature || signature2 == activeSignature) {
        /* Require semantic evidence beyond the signature, but accept a partial
         * image when any record still has a valid duplicated status/checksum. */
        return EepromValidRecordCount(ramImage) != 0 ? EEPROM_IMAGE_ACTIVE_REGION : EEPROM_IMAGE_INVALID;
    }
    if (signature1 != 0 || signature2 != 0)
        return EEPROM_IMAGE_OTHER_REGION;
    return EEPROM_IMAGE_INVALID;
}

/* Load exactly one raw 8 KiB file into ramImage (game-RAM order on return)
 * and select its byte order only when a known signature (or an all-FF blank
 * image) proves the interpretation. *legacyRamOrder = 1 when the file was
 * in legacy port (game-RAM) order and needs the byte-order migration. */
static EepromImageClass ReadAndClassifyEepromFile(const char* path, u8* ramImage, int* legacyRamOrder) {
    FILE* file = fopen(path, "rb");
    if (file == NULL)
        return EEPROM_IMAGE_INVALID;
    const size_t got = fread(ramImage, 1, EEPROM_SIZE, file);
    /* Emulators (libretro mGBA .srm) pad the 8 KiB image to 32/128 KiB with
     * 0xFF; accept that, but refuse any other trailing data. */
    int trailingOk = 1;
    if (got == EEPROM_SIZE) {
        u8 tail[4096];
        size_t n;
        while ((n = fread(tail, 1, sizeof(tail), file)) != 0) {
            if (!BufferIsAll(tail, n, 0xFF)) {
                trailingOk = 0;
                break;
            }
        }
    }
    const int readOk = !ferror(file);
    const int closeOk = fclose(file) == 0;
    if (got != EEPROM_SIZE || !trailingOk || !readOk || !closeOk)
        return EEPROM_IMAGE_INVALID;

    *legacyRamOrder = 0;
    EepromImageClass cls = ClassifyRamEepromImage(ramImage);
    if (cls == EEPROM_IMAGE_ACTIVE_REGION || cls == EEPROM_IMAGE_OTHER_REGION) {
        *legacyRamOrder = 1;
        return cls;
    }
    if (cls == EEPROM_IMAGE_BLANK)
        return cls;

    ReverseEepromBlocks(ramImage);
    return ClassifyRamEepromImage(ramImage);
}

/* Byte-for-byte copy of src to dst (pre-migration backup). 1 on success. */
static int CopyFileBytes(const char* src, const char* dst) {
    FILE* in = fopen(src, "rb");
    if (!in)
        return 0;
    FILE* out = fopen(dst, "wb");
    int ok = out != NULL;
    u8 buf[4096];
    size_t n;
    while (ok && (n = fread(buf, 1, sizeof(buf), in)) != 0)
        ok = fwrite(buf, 1, n, out) == n;
    ok = ok && !ferror(in);
    if (out)
        ok &= fclose(out) == 0;
    fclose(in);
    return ok;
}

static int WriteTemp(const char* tmp, const void* data, size_t size) {
    FILE* f = fopen(tmp, "wb");
    if (!f)
        return 0;
    int ok = fwrite(data, 1, size, f) == size && fflush(f) == 0;
#ifdef _WIN32
    if (ok)
        ok = _commit(_fileno(f)) == 0;
#else
    if (ok)
        ok = fsync(fileno(f)) == 0;
#endif
    if (fclose(f) != 0)
        ok = 0;
    if (!ok)
        remove(tmp);
    return ok;
}

static int ReplaceFileAtomic(const char* tmp, const char* path) {
#ifdef _WIN32
    int ok = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    int ok = rename(tmp, path) == 0;
#endif
    if (!ok)
        remove(tmp);
    return ok;
}

static int WriteAtomic(const char* path, const void* data, size_t size) {
    char tmp[PORT_COOP_PATH_SIZE + 16];
    if ((size_t)snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= sizeof(tmp))
        return 0;
    return WriteTemp(tmp, data, size) && ReplaceFileAtomic(tmp, path);
}

static int WriteEepromAtomic(const char* path) {
    static u8 disk[EEPROM_SIZE];
    memcpy(disk, sEeprom, EEPROM_SIZE);
    ReverseEepromBlocks(disk);
    return WriteAtomic(path, disk, sizeof(disk));
}

static void ProfileSidecar(char out[PORT_COOP_PATH_SIZE], const char* profile, const char* suffix) {
    /* Managed names always end in .sav and have at most 63 bytes. */
    snprintf(out, PORT_COOP_PATH_SIZE, "%.*s%s", (int)strlen(profile) - 4, profile, suffix);
}

void Port_Save_CoopPath(char out[PORT_COOP_PATH_SIZE]) {
    ProfileSidecar(out, sActivePath, ".coop");
}

/* Publish .coop first, then .sav. The journal holds the previous sidecar
 * and both disk-order EEPROM images. If interrupted between the renames,
 * the actual EEPROM determines which sidecar belongs to this profile.
 * Neither the vanilla save format nor its checksums need to change. */
typedef struct {
    char magic[7];
    u8 priorSize;
    u8 prior[PORT_COOP_IMAGE_SIZE], next[PORT_COOP_IMAGE_SIZE];
    u8 before[EEPROM_SIZE], after[EEPROM_SIZE];
} CoopJournal;
/* v1 stays byte-for-byte readable. A v2 journal adds the previous and
 * next randomizer files when the seed actually changes. Keep the large
 * scratch space off the stack; only the used prefix is written. */
#define MAX_RANDOMIZER_BYTES (256u * 1024u)
enum { STAGE_COOP = 1, STAGE_RANDO = 2, STAGE_FILE_EDIT = 4 };
typedef struct {
    CoopJournal pair;
    u32 flags, oldSize, newSize, checksum;
    u8 images[2 * MAX_RANDOMIZER_BYTES];
} SaveJournal;
static SaveJournal sJournal;
static int sCoopStaged;
static const char kJournalMagic[7] = "TMCPJ1";
static const char kTripleMagic[7] = "TMCPJ2";

static u32 JournalChecksum(size_t bytes) {
    u32 result = 2166136261u;
    const u8* data = (const u8*)&sJournal;
    for (size_t i = 0; i < bytes; ++i)
        result = (result ^ data[i]) * 16777619u;
    return result;
}

/* Return zero for missing, negative for unreadable/empty/oversized. */
static int ReadOptionalImage(const char* path, u8* data, size_t capacity) {
    FILE* f = fopen(path, "rb");
    if (!f)
        return errno == ENOENT ? 0 : -1;
    int size = (int)fread(data, 1, capacity, f);
    int ok = size > 0 && fgetc(f) == EOF && !ferror(f);
    if (fclose(f) != 0 || !ok)
        return -1;
    return size;
}

static int ValidPriorSize(int size) {
    return size == 0 || size == 8 || size == 15 || size == PORT_COOP_IMAGE_SIZE;
}

static int RestoreImage(const char* path, const u8* bytes, size_t size) {
    return size ? WriteAtomic(path, bytes, size) : (remove(path) == 0 || errno == ENOENT);
}

static int RecoverCoop(const char* profile) {
    char path[PORT_COOP_PATH_SIZE], random[PORT_COOP_PATH_SIZE], pending[PORT_COOP_PATH_SIZE + 10];
    ProfileSidecar(path, profile, ".coop");
    ProfileSidecar(random, profile, ".randomizer");
    snprintf(pending, sizeof(pending), "%s.pending", path);
    CoopJournal* pair = &sJournal.pair;
    int bytes = ReadOptionalImage(pending, (u8*)&sJournal, sizeof(sJournal));
    if (!bytes)
        return 1;
    if (bytes < (int)sizeof(*pair) || !ValidPriorSize(pair->priorSize))
        return 0;
    if (!memcmp(pair->magic, kJournalMagic, sizeof(kJournalMagic)) && bytes == (int)sizeof(*pair)) {
        sJournal.flags = STAGE_COOP;
    } else {
        if (memcmp(pair->magic, kTripleMagic, sizeof(kTripleMagic)) ||
            (size_t)bytes < offsetof(SaveJournal, images) ||
            !(sJournal.flags & STAGE_RANDO) || sJournal.flags > (STAGE_COOP | STAGE_RANDO) ||
            sJournal.oldSize > MAX_RANDOMIZER_BYTES || !sJournal.newSize ||
            sJournal.newSize > MAX_RANDOMIZER_BYTES ||
            (size_t)bytes != offsetof(SaveJournal, images) + sJournal.oldSize + sJournal.newSize)
            return 0;
        u32 expected = sJournal.checksum;
        sJournal.checksum = 0;
        if (expected != JournalChecksum((size_t)bytes))
            return 0;
    }
    u8 current[EEPROM_SIZE], actual[PORT_COOP_IMAGE_SIZE];
    FILE* f = fopen(profile, "rb");
    if (!f)
        return 0;
    int ok = fread(current, sizeof(current), 1, f) == 1;
    if (fclose(f) != 0 || !ok)
        return 0;
    const int oldMain = !memcmp(current, pair->before, sizeof(current));
    const int newMain = !memcmp(current, pair->after, sizeof(current));
    int oldSide = 1, newSide = 1, oldSeed = 1, newSeed = 1;
    if (sJournal.flags & STAGE_COOP) {
        int size = ReadOptionalImage(path, actual, sizeof(actual));
        oldSide = size == pair->priorSize && !memcmp(actual, pair->prior, (size_t)size);
        newSide = size == PORT_COOP_IMAGE_SIZE && !memcmp(actual, pair->next, sizeof(actual));
    }
    if (sJournal.flags & STAGE_RANDO) {
        static u8 seed[MAX_RANDOMIZER_BYTES];
        int size = ReadOptionalImage(random, seed, sizeof(seed));
        oldSeed = size == (int)sJournal.oldSize && !memcmp(seed, sJournal.images, (size_t)size);
        newSeed = size == (int)sJournal.newSize && !memcmp(seed, sJournal.images + sJournal.oldSize, (size_t)size);
    }
    if ((!oldMain && !newMain) || (!oldSide && !newSide) || (!oldSeed && !newSeed))
        return 0; /* externally changed or corrupt, never guess */
    /* If the EEPROM did not change, finish only a fully published pair. */
    int committed = newMain && (!oldMain || (newSide && newSeed));
    if (committed) {
        if (!newSide && !WriteAtomic(path, pair->next, sizeof(pair->next)))
            return 0;
        if (!newSeed && !WriteAtomic(random, sJournal.images + sJournal.oldSize, sJournal.newSize))
            return 0;
    } else {
        if (!oldSide && !RestoreImage(path, pair->prior, pair->priorSize))
            return 0;
        if (!oldSeed && !RestoreImage(random, sJournal.images, sJournal.oldSize))
            return 0;
    }
    char tmp[PORT_COOP_PATH_SIZE + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", profile);
    if (ReadOptionalImage(tmp, current, sizeof(current)) == EEPROM_SIZE && !memcmp(current, pair->after, sizeof(current)))
        remove(tmp);
    if (sJournal.flags & STAGE_RANDO) {
        snprintf(tmp, sizeof(tmp), "%s.tmp", random);
        remove(tmp);
    }
    return remove(pending) == 0;
}

static int BeginStaging(void) {
    if (!sSaveTxnDepth && sEepromDirty)
        Port_Save_Flush();
    if (sEepromWriteBlocked || sSaveTxnDepth || sEepromDirty || !sEepromInited)
        return 0;
    if (!sCoopStaged) {
        memset(&sJournal, 0, offsetof(SaveJournal, images));
        memcpy(sJournal.pair.before, sEeprom, EEPROM_SIZE);
    }
    return 1;
}

/* Call after staging any changed sidecars. Even a plain file operation
 * (e.g. deleting a solo slot) needs rollback if the UI reports failure.
 * Keep the original retry-on-flush behavior for ordinary unstaged saves. */
int Port_Save_StageFileEdit(void) {
    if (sCoopStaged)
        return 1;
    if (!BeginStaging())
        return 0;
    sCoopStaged = STAGE_FILE_EDIT;
    return 1;
}

void Port_Save_CancelStaging(void) {
    sCoopStaged = 0;
}

int Port_Save_StageCoop(const unsigned char image[PORT_COOP_IMAGE_SIZE]) {
    if (!BeginStaging() || (sCoopStaged & STAGE_COOP))
        return 0;
    memcpy(sJournal.pair.next, image, PORT_COOP_IMAGE_SIZE);
    sCoopStaged |= STAGE_COOP;
    return 1;
}

int Port_Save_StageRandomizer(const void* image, unsigned size) {
    if (!image || !size || size > MAX_RANDOMIZER_BYTES || !BeginStaging() || (sCoopStaged & STAGE_RANDO))
        return 0;
    char path[PORT_COOP_PATH_SIZE];
    ProfileSidecar(path, sActivePath, ".randomizer");
    int n = ReadOptionalImage(path, sJournal.images, MAX_RANDOMIZER_BYTES);
    if (n < 0)
        return 0;
    if ((unsigned)n == size && !memcmp(sJournal.images, image, size))
        return 1;
    sJournal.oldSize = (u32)n;
    sJournal.newSize = size;
    memcpy(sJournal.images + n, image, size);
    sCoopStaged |= STAGE_RANDO;
    return 1;
}

static int CommitCoop(void) {
    char path[PORT_COOP_PATH_SIZE], pending[PORT_COOP_PATH_SIZE + 10], tmp[SAVE_FILENAME_MAX + 8];
    char random[PORT_COOP_PATH_SIZE], seedTmp[PORT_COOP_PATH_SIZE + 8];
    Port_Save_CoopPath(path);
    ProfileSidecar(random, sActivePath, ".randomizer");
    snprintf(pending, sizeof(pending), "%s.pending", path);
    snprintf(tmp, sizeof(tmp), "%s.tmp", sActivePath);
    snprintf(seedTmp, sizeof(seedTmp), "%s.tmp", random);
    CoopJournal* pair = &sJournal.pair;
    const int coop = sCoopStaged & STAGE_COOP, seed = sCoopStaged & STAGE_RANDO;
    if (coop) {
        int size = ReadOptionalImage(path, pair->prior, sizeof(pair->prior));
        if (!ValidPriorSize(size))
            return 0;
        pair->priorSize = (u8)size;
    }
    memcpy(pair->after, sEeprom, EEPROM_SIZE);
    ReverseEepromBlocks(pair->after);
    if (!WriteTemp(tmp, pair->after, EEPROM_SIZE))
        return 0;
    if (seed && !WriteTemp(seedTmp, sJournal.images + sJournal.oldSize, sJournal.newSize)) {
        remove(tmp);
        return 0;
    }
    size_t bytes = sizeof(*pair);
    ReverseEepromBlocks(pair->before);
    memcpy(pair->magic, seed ? kTripleMagic : kJournalMagic, sizeof(kJournalMagic));
    if (seed) {
        sJournal.flags = sCoopStaged;
        bytes = offsetof(SaveJournal, images) + sJournal.oldSize + sJournal.newSize;
        sJournal.checksum = JournalChecksum(bytes);
    }
    int prepared = WriteAtomic(pending, &sJournal, bytes);
    ReverseEepromBlocks(pair->before);
    int sideDone = prepared && (!coop || WriteAtomic(path, pair->next, sizeof(pair->next)));
    int seedDone = sideDone && (!seed || ReplaceFileAtomic(seedTmp, random));
    int ok = seedDone && ReplaceFileAtomic(tmp, sActivePath);
    if (!ok) {
        remove(tmp);
        if (seed)
            remove(seedTmp);
        int rollback = 1;
        if (seedDone && seed && !RestoreImage(random, sJournal.images, sJournal.oldSize))
            rollback = 0;
        if (sideDone && coop && !RestoreImage(path, pair->prior, pair->priorSize))
            rollback = 0;
        if (!rollback) {
            sEepromWriteBlocked = 1;
            return 0; /* retain the journal for recovery */
        }
    }
    if (prepared && remove(pending) != 0)
        sEepromWriteBlocked = 1;
    return ok;
}

static void FlushEepromFile(void);
static int IsManagedProfilePath(const char* path);

/* ---- Persistence -------------------------------------------------------- */

#ifdef MULTI_REGION
/*
 * Region-isolated saves (M5). The fat binary plays USA/EU/JP from one executable;
 * each region's in-game save signature differs ("ZELDA 5" USA vs "ZELDA 3" EU/JP),
 * so a shared save file makes InitSaveData wipe the other region's data on load.
 * Give each region its own default store so switching ROMs never wipes or corrupts:
 *   USA -> tmc.sav (unchanged, back-compat with existing installs)
 *   EU  -> tmc_eu.sav
 *   JP  -> tmc_jp.sav
 * An explicit named profile (config.json) is region-agnostic and left untouched.
 * Resolved lazily here because the active region is only known after Port_LoadRom,
 * which runs after the startup Port_Save_SetActivePath() call.
 */
static void ResolveRegionDefaultPath(void) {
    const char* name;
    if (sExplicitProfile) {
        return;
    }
    if (REGION_IS_EU) {
        name = "tmc_eu.sav";
    } else if (REGION_IS_JP) {
        name = "tmc_jp.sav";
    } else {
        name = DEFAULT_SAVE_FILENAME; /* USA baseline keeps tmc.sav */
    }
    snprintf(sActivePath, sizeof(sActivePath), "%s", name);
}
#endif

int Port_Save_TryLockProfile(void) {
    if (sProfileLock != NO_LOCK)
        return 1;
#ifdef MULTI_REGION
    ResolveRegionDefaultPath();
#endif
    sProfileLock = LockProfile(sActivePath);
    if (sProfileLock == NO_LOCK) {
        sProfileBusy = 1;
        return 0;
    }
    if (sProfileBusy)
        sEepromInited = 0;
    sProfileBusy = 0;
    return 1;
}

static void LoadEepromFile(void) {
    int legacyRamOrder = 0;
    if (!Port_Save_TryLockProfile()) {
        fprintf(stderr, "[SAVE] %s is in use or unavailable. Writes disabled.\n", sActivePath);
        memset(sEeprom, 0xff, sizeof(sEeprom));
        sEepromWriteBlocked = 1;
        return;
    }
    sEepromWriteBlocked = 0;
    if (!RecoverCoop(sActivePath)) {
        fprintf(stderr, "[SAVE] Incomplete co-op transaction on %s. Writes disabled.\n", sActivePath);
        memset(sEeprom, 0xff, sizeof(sEeprom));
        sEepromWriteBlocked = 1;
        return;
    }
    FILE* probe = fopen(sActivePath, "rb");
    if (!probe) {
        const int openError = errno;
        memset(sEeprom, 0xFF, EEPROM_SIZE); /* blank EEPROM = 0xFF */
        if (openError == ENOENT) {
            fprintf(stderr, "[SAVE] No save file at %s, starting fresh.\n", sActivePath);
        } else {
            sEepromWriteBlocked = 1;
            fprintf(stderr, "[SAVE] ERROR: cannot read %s; writes are disabled and the file is untouched.\n",
                    sActivePath);
        }
        return;
    }
    fclose(probe);

    switch (ReadAndClassifyEepromFile(sActivePath, sEeprom, &legacyRamOrder)) {
    case EEPROM_IMAGE_INVALID:
        memset(sEeprom, 0xFF, EEPROM_SIZE);
        sEepromWriteBlocked = 1;
        fprintf(stderr,
                "[SAVE] ERROR: %s is not one exact, recognized 8 KiB EEPROM image; writes are disabled and the "
                "file is untouched.\n",
                sActivePath);
        return;
    case EEPROM_IMAGE_OTHER_REGION:
        memset(sEeprom, 0xFF, EEPROM_SIZE);
        sEepromWriteBlocked = 1;
        fprintf(stderr,
                "[SAVE] ERROR: %s belongs to another ROM region; writes are disabled so InitSaveData cannot erase "
                "it.\n",
                sActivePath);
        return;
    case EEPROM_IMAGE_BLANK:
        fprintf(stderr, "[SAVE] Loaded blank EEPROM image: %s\n", sActivePath);
        return;
    case EEPROM_IMAGE_ACTIVE_REGION:
        break;
    }

    /* Unstamped slots are migrated when SlotHasLegacyFlagLayout recognizes
     * the old PC layout. Recovery overrides: TMC_SAVE_RETAIL_LAYOUT=1 never
     * shifts; TMC_SAVE_MIGRATE_LEGACY_FLAGS=1 shifts every unstamped slot. */
    const char* retailEnv = getenv("TMC_SAVE_RETAIL_LAYOUT");
    const char* legacyEnv = getenv("TMC_SAVE_MIGRATE_LEGACY_FLAGS");
    const int neverShift = retailEnv && *retailEnv && *retailEnv != '0';
    const int forceShift = legacyEnv && strcmp(legacyEnv, "1") == 0;
    u8 migrated[EEPROM_SIZE];
    memcpy(migrated, sEeprom, sizeof(migrated));
    const int shifted = neverShift ? 0 : MigrateEepromFlagLayout(migrated, forceShift);

    if (legacyRamOrder || shifted) {
        /* Keep the untouched on-disk bytes as .bak, then rewrite the file. */
        char bak[SAVE_FILENAME_MAX + 4];
        snprintf(bak, sizeof(bak), "%s.bak", sActivePath);
        const int backedUp = CopyFileBytes(sActivePath, bak);
        if (!backedUp) {
            sEepromWriteBlocked = 1;
            fprintf(stderr, "[SAVE] Cannot back up %s; migration and writes are disabled.\n", sActivePath);
            return;
        }
        if (shifted)
            memcpy(sEeprom, migrated, sizeof(sEeprom));
        if (legacyRamOrder)
            fprintf(stderr, "[SAVE] Migrating %s to mGBA byte order (backup: %s).\n", sActivePath, bak);
        if (shifted)
            fprintf(stderr, "[SAVE] migrated legacy flag layout in %d slot copies of %s (backup: %s).\n", shifted,
                    sActivePath, bak);
        sEepromDirty = 1;
        FlushEepromFile();
    } else {
        /* ReadAndClassifyEepromFile already converted mGBA/VBA-M order to
         * game-RAM order after validating the active-region signature. */
        fprintf(stderr, "[SAVE] Loaded save file: %s\n", sActivePath);
    }
}

static void FlushEepromFile(void) {
    if (!sEepromDirty)
        return;
    if (WriteEepromAtomic(sActivePath)) {
        sEepromDirty = 0;
        if (sFlushFailedLast) {
            fprintf(stderr, "[SAVE] atomic write of %s recovered.\n", sActivePath);
            sFlushFailedLast = 0;
        }
    } else {
        /* Keep the dirty flag so the next flush retries; log once per
         * failure burst, not once per block write. */
        if (!sFlushFailedLast) {
            fprintf(stderr, "[SAVE] ERROR: atomic write of %s failed; will retry.\n", sActivePath);
            sFlushFailedLast = 1;
        }
    }
}

/* ---- Save transactions (#19) --------------------------------------------
 * A single in-game save is ~324 back-to-back EEPROMWrite0_8k_Check calls
 * (two full SaveFile copies + status blocks). Flushing the 8 KB file
 * atomically (temp+fsync+rename) per BLOCK meant ~324 fsync'd rewrites on
 * the game thread — a 150 ms..multi-second hitch. The game's save entry
 * points (src/save.c DataDoubleWriteWithStatus) bracket the burst so the
 * whole transaction flushes exactly once at the end. */
void Port_Save_BeginTransaction(void) {
    sSaveTxnDepth++;
}

/* Returns 1 when everything the transaction wrote is durably on disk. A
 * write-blocked profile never reports success: the game must show the
 * save-failed path instead of believing a save it could not make. */
int Port_Save_EndTransaction(void) {
    if (sSaveTxnDepth > 0)
        sSaveTxnDepth--;
    if (!sSaveTxnDepth && sCoopStaged) {
        int ok = sEepromDirty && !sEepromWriteBlocked &&
                 (sCoopStaged == STAGE_FILE_EDIT ? WriteEepromAtomic(sActivePath) : CommitCoop());
        sCoopStaged = 0;
        if (!ok) {
            /* A retry must repeat the whole operation, including the UI. */
            memcpy(sEeprom, sJournal.pair.before, EEPROM_SIZE);
            fprintf(stderr, "[SAVE] Failed to commit save operation for %s.\n", sActivePath);
        }
        sEepromDirty = 0;
        return ok;
    }
    if (sSaveTxnDepth == 0)
        FlushEepromFile();
    return !sEepromWriteBlocked && !sEepromDirty;
}

void Port_Save_Flush(void) {
    if (sEepromInited && sEepromDirty)
        FlushEepromFile();
}

/* ---- EEPROM BIOS API ---------------------------------------------------- */

u16 EEPROMConfigure(u16 type) {
    if (!sEepromInited) {
        LoadEepromFile();
        sEepromInited = 1;
    }
    /* type = 0x40 → 8 KB, type = 4 → 512 B. We always emulate 8 KB. */
    (void)type;
    return 0; /* success */
}

u16 EEPROMRead(u16 block, u16* dest) {
    if (!sEepromInited) {
        LoadEepromFile();
        sEepromInited = 1;
    }
    if (block >= EEPROM_BLOCKS)
        return 0x80FF; /* EEPROM_OUT_OF_RANGE */

    memcpy(dest, &sEeprom[block * EEPROM_BLOCK], EEPROM_BLOCK);
    return 0; /* success */
}

u16 EEPROMWrite0_8k_Check(u16 block, const u16* src) {
    if (!sEepromInited) {
        LoadEepromFile();
        sEepromInited = 1;
    }
    if (block >= EEPROM_BLOCKS)
        return 0x80FF; /* EEPROM_OUT_OF_RANGE */
    if (sEepromWriteBlocked)
        return 0x8000; /* preserve malformed/wrong-region backing file */

    memcpy(&sEeprom[block * EEPROM_BLOCK], src, EEPROM_BLOCK);
    sEepromDirty = 1;

    /* Flush immediately (crash safety) unless a save transaction is open —
     * then the single flush happens at Port_Save_EndTransaction(). */
    if (sSaveTxnDepth == 0)
        FlushEepromFile();
    return 0; /* success */
}

u16 EEPROMCompare(u16 block, const u16* src) {
    if (!sEepromInited) {
        LoadEepromFile();
        sEepromInited = 1;
    }
    if (block >= EEPROM_BLOCKS)
        return 0x80FF; /* EEPROM_OUT_OF_RANGE */

    if (memcmp(&sEeprom[block * EEPROM_BLOCK], src, EEPROM_BLOCK) != 0)
        return 0x8000; /* EEPROM_COMPARE_FAILED */

    return 0; /* match */
}

/* ---- Profile management ------------------------------------------------- */

/* Public: invoked by port_main.c once at startup to honour the persisted
 * choice from config.json. Quietly no-ops on a missing/null path so the
 * default tmc.sav stays in effect. Returns 0 without switching if pending
 * writes cannot be flushed; callers must not persist the requested profile. */
int Port_Save_SetActivePath(const char* path) {
    if (sSaveTxnDepth || sCoopStaged)
        return 0;
    if (path == NULL || path[0] == '\0') {
        path = DEFAULT_SAVE_FILENAME;
    } else if (!IsManagedProfilePath(path)) {
        /* The active-profile name comes from config.json (user-editable);
         * refuse anything outside the tmc.sav / tmc_<name>.sav lane so a
         * crafted value can't redirect saves elsewhere on disk. */
        fprintf(stderr, "[SAVE] Ignoring unmanaged save profile '%s'; using %s.\n", path, DEFAULT_SAVE_FILENAME);
        path = DEFAULT_SAVE_FILENAME;
    }
    /* If the EEPROM was already loaded under the old path, flush it
     * first so the user doesn't lose pending writes when switching. */
    if (sEepromInited && sEepromDirty) {
        FlushEepromFile();
        if (sEepromDirty) {
            fprintf(stderr, "[SAVE] Profile switch refused: %s still has unsaved changes.\n", sActivePath);
            return 0;
        }
    }
    const int named = strcmp(path, DEFAULT_SAVE_FILENAME) != 0;
    char target[SAVE_FILENAME_MAX];
    snprintf(target, sizeof(target), "%s", path);
    if (sProfileLock != NO_LOCK) {
#ifdef MULTI_REGION
        if (!named && (REGION_IS_EU || REGION_IS_JP))
            snprintf(target, sizeof(target), "%s", REGION_IS_EU ? "tmc_eu.sav" : "tmc_jp.sav");
#endif
        if (strcmp(sActivePath, target) != 0) {
            ProfileLock next = LockProfile(target);
            if (next == NO_LOCK)
                return 0;
            UnlockProfile(sProfileLock);
            sProfileLock = next;
        }
    }
    strcpy(sActivePath, target);
    sProfileBusy = 0;
    /* A named profile (anything other than the default tmc.sav) is the user's
     * explicit, region-agnostic choice; the multi-region per-region default
     * (ResolveRegionDefaultPath) must not override it. */
    sExplicitProfile = named;
    /* Force a reload on next access so any read after this point hits
     * the new file. */
    sEepromInited = 0;
    sEepromDirty = 0;
    sEepromWriteBlocked = 0;
    return 1;
}

const char* Port_Save_GetActivePath(void) {
    return sActivePath;
}

/* Keep saved partner slots and randomizer bindings with a copied or
 * renamed profile. Refuse destinations with orphaned files or a pending
 * transaction. Never copy quicksaves: they belong to the original run. */
static const char* const kSidecars[] = { ".coop", ".randomizer" };

static int PathPresent(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f)
        return errno == ENOENT ? 0 : -1;
    fclose(f);
    return 1;
}

static int TransferProfile(const char* from, const char* to, int move) {
    char src[2][PORT_COOP_PATH_SIZE], dst[2][PORT_COOP_PATH_SIZE];
    int transferred[2] = { 0, 0 };
    char journal[PORT_COOP_PATH_SIZE + 10];
    if (PathPresent(to) || !RecoverCoop(from))
        return 0;
    for (int i = 0; i < 2; ++i) {
        ProfileSidecar(src[i], from, kSidecars[i]);
        ProfileSidecar(dst[i], to, kSidecars[i]);
        if (PathPresent(dst[i]))
            return 0;
    }
    snprintf(journal, sizeof(journal), "%s.pending", dst[0]);
    if (PathPresent(journal))
        return 0;
    for (int i = 0; i < 2; ++i) {
        int present = PathPresent(src[i]);
        if (!present)
            continue;
        if (present < 0)
            goto rollback;
        if (move) {
            if (rename(src[i], dst[i]) != 0)
                goto rollback;
        } else if (!CopyFileBytes(src[i], dst[i])) {
            remove(dst[i]);
            goto rollback;
        }
        transferred[i] = 1;
    }
    if (move ? rename(from, to) == 0 : WriteEepromAtomic(to))
        return 1;
rollback:
    for (int i = 0; i < 2; ++i) {
        if (transferred[i]) {
            if (move)
                rename(dst[i], src[i]);
            else
                remove(dst[i]);
        }
    }
    return 0;
}

/* Snapshot the in-memory EEPROM into a named profile file without
 * changing the active profile. Useful for "Save current state as a new
 * profile" — keep playing in the current profile while the named copy
 * captures right-now state. Returns 0 on failure. */
int Port_Save_SaveAsProfile(const char* path) {
    if (path == NULL || path[0] == '\0')
        return 0;
    /* Only allow writing into the managed profile lane so the "save as"
     * UI can't be pointed at an arbitrary host path. */
    if (!IsManagedProfilePath(path))
        return 0;
    /* Ensure EEPROM was loaded at least once so we have meaningful data
     * to copy. (Right after launch, before any read, sEeprom is zeroed.) */
    if (!sEepromInited) {
        LoadEepromFile();
        sEepromInited = 1;
    }
    if (sEepromWriteBlocked || sEepromDirty || sSaveTxnDepth)
        return 0;
    ProfileLock target = LockProfile(path);
    if (target == NO_LOCK)
        return 0;
    int ok = TransferProfile(sActivePath, path, 0);
    UnlockProfile(target);
    return ok;
}

/* List `tmc.sav` and `tmc_*.sav` files in cwd. Caller passes a fixed-
 * size [count][SAVE_FILENAME_MAX] char buffer; we fill up to `max` entries
 * and return the count written. Order is filesystem-defined. */
int Port_Save_ListProfiles(char out[][SAVE_FILENAME_MAX], int max) {
    int n = 0;
#ifdef _WIN32
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA("tmc*.sav", &fd);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    do {
        if (n >= max)
            break;
        const char* name = fd.cFileName;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && IsManagedProfilePath(name))
            strcpy(out[n++], name);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR* d = opendir(".");
    if (!d)
        return 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (n >= max)
            break;
        const char* name = ent->d_name;
        /* Never truncate a name into a different, selectable profile. */
        struct stat st;
        if (IsManagedProfilePath(name) && stat(name, &st) == 0 && S_ISREG(st.st_mode))
            strcpy(out[n++], name);
    }
    closedir(d);
#endif
    return n;
}

int Port_Save_FilenameMax(void) {
    return SAVE_FILENAME_MAX;
}

/* Returns 1 if the path is something we created and should be willing
 * to delete or rename — tmc.sav or tmc_<name>.sav. Anything else gets
 * refused so a stray ../../etc/passwd argument can't escape the
 * profile lane. */
static int IsManagedProfilePath(const char* path) {
    if (path == NULL || path[0] == '\0')
        return 0;
    if (strchr(path, '/') != NULL)
        return 0;
    if (strchr(path, '\\') != NULL)
        return 0;
    if (strstr(path, "..") != NULL)
        return 0;
    if (strcmp(path, DEFAULT_SAVE_FILENAME) == 0)
        return 1;
    if (strncmp(path, "tmc_", 4) != 0)
        return 0;
    const size_t len = strlen(path);
    if (len <= 8 || len >= SAVE_FILENAME_MAX)
        return 0; /* "tmc_X.sav" minimum */
    if (strcmp(path + len - 4, ".sav") != 0)
        return 0;
    return 1;
}

/* Delete a profile file. Refuses if the profile is currently active
 * (caller should switch first) or if the name doesn't look like one
 * of ours. Returns 1 on success. */
int Port_Save_DeleteProfile(const char* path) {
    if (!IsManagedProfilePath(path))
        return 0;
    if (strcmp(path, sActivePath) == 0)
        return 0; /* refuse to delete active */
    ProfileLock target = LockProfile(path);
    if (target == NO_LOCK)
        return 0;
    if (!RecoverCoop(path) || remove(path) != 0) {
        UnlockProfile(target);
        return 0;
    }
    int ok = 1;
    for (int i = 0; i < 2; ++i) {
        char sidecar[PORT_COOP_PATH_SIZE];
        ProfileSidecar(sidecar, path, kSidecars[i]);
        if (remove(sidecar) != 0 && errno != ENOENT)
            ok = 0;
    }
    UnlockProfile(target);
    return ok;
}

/* Rename a profile file. Both args must look like managed profile
 * names. The default tmc.sav cannot be renamed away (it's our fallback
 * for fresh installs). If renaming the active profile, also updates
 * sActivePath so subsequent reads/writes hit the new name. */
int Port_Save_RenameProfile(const char* oldPath, const char* newPath) {
    if (!IsManagedProfilePath(oldPath))
        return 0;
    if (!IsManagedProfilePath(newPath))
        return 0;
    if (strcmp(oldPath, DEFAULT_SAVE_FILENAME) == 0)
        return 0; /* don't rename default away */
    if (strcmp(oldPath, newPath) == 0)
        return 1; /* no-op */
    if (sSaveTxnDepth || sEepromDirty)
        return 0;
    const int active = strcmp(oldPath, sActivePath) == 0;
    ProfileLock source = active && sProfileLock != NO_LOCK ? sProfileLock : LockProfile(oldPath);
    if (source == NO_LOCK)
        return 0;
    ProfileLock target = LockProfile(newPath);
    int ok = target != NO_LOCK && TransferProfile(oldPath, newPath, 1);
    if (ok && active) {
        sProfileLock = target;
        sExplicitProfile = 1;
        strncpy(sActivePath, newPath, SAVE_FILENAME_MAX - 1);
        sActivePath[SAVE_FILENAME_MAX - 1] = '\0';
    } else {
        UnlockProfile(target);
    }
    if (source != sProfileLock)
        UnlockProfile(source);
    return ok;
}
