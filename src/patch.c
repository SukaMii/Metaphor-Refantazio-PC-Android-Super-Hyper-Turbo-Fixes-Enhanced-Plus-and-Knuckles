/* Minimal code patching: absolute jumps, a trampoline for a known prologue, and IAT hooks. */
#include "mcpu.h"
#include <string.h>

int patch_bytes(void* dst, const void* src, size_t n)
{
    DWORD old;
    if (!VirtualProtect(dst, n, PAGE_EXECUTE_READWRITE, &old))
        return 0;
    memcpy(dst, src, n);
    VirtualProtect(dst, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), dst, n);
    return 1;
}

/* jmp qword ptr [rip+0]; dq target  (14 bytes). Remaining room is filled with int3. */
int patch_abs_jmp(void* at, void* to, size_t room)
{
    uint8_t buf[32];
    if (room < 14 || room > sizeof(buf))
        return 0;
    memset(buf, 0xCC, room);
    buf[0] = 0xFF;
    buf[1] = 0x25;
    memset(buf + 2, 0, 4);
    memcpy(buf + 6, &to, 8);
    return patch_bytes(at, buf, room);
}

/* Copy `prologue_len` position-independent bytes and append a jump back. */
void* make_trampoline(const uint8_t* orig, size_t prologue_len)
{
    uint8_t* t = (uint8_t*)VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!t)
        return NULL;
    memcpy(t, orig, prologue_len);
    const uint8_t* back = orig + prologue_len;
    t[prologue_len + 0] = 0xFF;
    t[prologue_len + 1] = 0x25;
    memset(t + prologue_len + 2, 0, 4);
    memcpy(t + prologue_len + 6, &back, 8);
    DWORD old;
    VirtualProtect(t, 64, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), t, 64);
    return t;
}

/* Replace every IAT slot of `mod` that imports `func` (by name, any DLL). */
int iat_hook(HMODULE mod, const char* func, void* hook, void** orig_out)
{
    uint8_t* base = (uint8_t*)mod;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY* dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir->VirtualAddress)
        return 0;
    int hits = 0;
    IMAGE_IMPORT_DESCRIPTOR* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir->VirtualAddress);
    for (; imp->Name; imp++) {
        if (!imp->OriginalFirstThunk)
            continue;
        IMAGE_THUNK_DATA64* names = (IMAGE_THUNK_DATA64*)(base + imp->OriginalFirstThunk);
        IMAGE_THUNK_DATA64* slots = (IMAGE_THUNK_DATA64*)(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; names++, slots++) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal))
                continue;
            IMAGE_IMPORT_BY_NAME* ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
            if (strcmp((const char*)ibn->Name, func) != 0)
                continue;
            void* cur = (void*)slots->u1.Function;
            if (cur == hook)
                continue;
            if (orig_out && hits == 0)
                *orig_out = cur; /* chain to whatever the slot pointed at (system or another hook) */
            uint64_t v = (uint64_t)hook;
            if (patch_bytes(&slots->u1.Function, &v, sizeof(v)))
                hits++;
        }
    }
    return hits;
}

/* The stubs must be within +-2 GB of the patched calls (rel32). First choice: the int3
 * padding between the EXE's functions (METAPHOR.exe has ~740 runs of 20+ bytes); else a
 * page allocated just below the EXE. */
int g_sc_force_near; /* tests */

static uint8_t* find_cave(size_t need)
{
    uint8_t* text;
    size_t len;
    if (!sig_text_range(game_base(), &text, &len))
        return NULL;
    size_t run = 0;
    for (size_t i = 0; i < len; i++) {
        if (text[i] != 0xCC) {
            run = 0;
            continue;
        }
        if (++run == need + 2) /* keep one int3 on each side */
            return text + i + 1 - run + 1;
    }
    return NULL;
}

static uint8_t* g_near;
static size_t g_near_used;

uint8_t* near_mem(size_t n)
{
    if (!g_near) {
        uint8_t* base = game_base();
        for (uintptr_t d = 0x10000; d < 0x70000000 && !g_near; d += 0x10000)
            g_near = (uint8_t*)VirtualAlloc(base - d, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (!g_near)
            return NULL;
    }
    if (g_near_used + n > 0x1000)
        return NULL;
    uint8_t* p = g_near + g_near_used;
    g_near_used = (g_near_used + n + 15) & ~(size_t)15;
    return p;
}

/* stub: [mov rdx, <reg>]; jmp qword ptr [rip+0]; dq target */
uint8_t* near_stub(const uint8_t* prefix, size_t plen, void* target)
{
    uint8_t buf[32];
    size_t n = 0;
    if (plen)
        memcpy(buf, prefix, plen);
    n = plen;
    buf[n++] = 0xFF, buf[n++] = 0x25;
    memset(buf + n, 0, 4), n += 4;
    memcpy(buf + n, &target, 8), n += 8;
    uint8_t* at = g_sc_force_near ? NULL : find_cave(n);
    if (at && patch_bytes(at, buf, n))
        return at;
    at = near_mem(n);
    if (!at)
        return NULL;
    memcpy(at, buf, n);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return at;
}

/* a 5-byte call or jump */
int retarget_rel32(uint8_t* site, void* to)
{
    if (site[0] != 0xE8 && site[0] != 0xE9)
        return 0;
    intptr_t d = (uint8_t*)to - (site + 5);
    if (d < INT32_MIN || d > INT32_MAX)
        return 0;
    int32_t rel = (int32_t)d;
    return patch_bytes(site + 1, &rel, 4);
}

const char* near_where(void) { return g_near ? "in a page below the EXE" : "in the EXE's int3 padding"; }
