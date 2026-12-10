// One IAT patcher for the whole mod. updater (user32), gamma_fix (gdi32) and rinput
// (user32) all need the same walk, and it used to be copy-pasted per module.
//
// CoDMP.exe imports WSOCK32.dll by ORDINAL only (no names in its thunk table), so the
// walk matches either a name or an ordinal (net_diag: sendto = 20, recvfrom = 17).

#include "core/iat.h"

#include "core/logger.h"

#include <cstring>

namespace patches {

namespace {

// The import slot of <dll>!<func> (func set) or <dll>!#<ordinal> (func null) in the
// main EXE, or null.
void** iat_slot_impl(const char* dll_name, const char* func, WORD ordinal) {
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    if (!base) return nullptr;
    auto dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
    DWORD imp_rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (!imp_rva) return nullptr;

    auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + imp_rva);
    for (; imp->Name; ++imp) {
        const char* dll = (const char*)(base + imp->Name);
        if (_stricmp(dll, dll_name) != 0) continue;
        DWORD orig_rva = imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk;
        auto orig = (IMAGE_THUNK_DATA*)(base + orig_rva);
        auto iat  = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (; orig->u1.AddressOfData; ++orig, ++iat) {
            const bool by_ordinal = (orig->u1.Ordinal & IMAGE_ORDINAL_FLAG) != 0;
            if (func) {
                if (by_ordinal) continue;
                auto ibn = (IMAGE_IMPORT_BY_NAME*)(base + orig->u1.AddressOfData);
                if (strcmp((const char*)ibn->Name, func) != 0) continue;
            } else {
                if (!by_ordinal || IMAGE_ORDINAL(orig->u1.Ordinal) != ordinal) continue;
            }
            return (void**)&iat->u1.Function;
        }
    }
    return nullptr;
}

// swap the slot's function for new_fn, return what it held
void* hook_slot(void** slot, void* new_fn) {
    if (!slot) return nullptr;
    void* real = *slot;
    DWORD op = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &op)) return nullptr;
    *slot = new_fn;
    VirtualProtect(slot, sizeof(void*), op, &op);
    return real;
}

// ---- PECompact'd Steam exe: slots known by address (retail 1.5 layout, base 0x400000)
struct KnownSlot { const char* dll; const char* func; WORD ordinal; uintptr_t va; };
const KnownSlot kKnownSlots[] = {
    {"gdi32.dll",   "SwapBuffers", 0,  0x00576050},
    {"wsock32.dll", nullptr,       20, 0x0057636c},   // sendto
    {"wsock32.dll", nullptr,       17, 0x005763a0},   // recvfrom
};

const KnownSlot* known_slot(const char* dll, const char* func, WORD ordinal) {
    if ((uintptr_t)GetModuleHandleA(NULL) != 0x400000) return nullptr;
    for (const KnownSlot& k : kKnownSlots) {
        if (_stricmp(k.dll, dll) != 0) continue;
        if (func ? (k.func && strcmp(k.func, func) == 0) : (!k.func && k.ordinal == ordinal)) return &k;
    }
    return nullptr;
}

bool readable_slot(uintptr_t va) {
    MEMORY_BASIC_INFORMATION mbi;
    return VirtualQuery((void*)va, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT &&
           (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                           PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) &&
           !(mbi.Protect & PAGE_GUARD);
}

struct Pending {
    const KnownSlot* k;
    void*  new_fn;
    void** orig_out;
    const char* what;
    bool   done;
};
Pending  g_pending[8];
int      g_npending = 0;
DWORD    g_pending_since = 0;
bool     g_gave_up = false;
volatile LONG g_left = 0;          // queued and not yet installed (the watcher's fast path)
SRWLOCK  g_pending_lock = SRWLOCK_INIT;

// what a queued hook may find in its slot: the export itself, or one of ours chained on it
bool slot_ready(const KnownSlot* k, void* cur, void* real) {
    if (!cur) return false;
    if (real && cur == real) return true;
    for (int i = 0; i < g_npending; ++i)
        if (g_pending[i].done && g_pending[i].k == k && g_pending[i].new_fn == cur) return true;
    return false;
}

}  // namespace

bool iat_hook_packed(const char* dll, const char* func, WORD ordinal, void* new_fn,
                     void** orig_out, const char* what) {
    const KnownSlot* k = known_slot(dll, func, ordinal);
    if (!k || !orig_out) return false;
    AcquireSRWLockExclusive(&g_pending_lock);
    bool ok = g_npending < (int)(sizeof(g_pending) / sizeof(g_pending[0]));
    if (ok) {
        g_pending[g_npending++] = {k, new_fn, orig_out, what, false};
        InterlockedIncrement(&g_left);
        if (!g_pending_since) g_pending_since = GetTickCount();
    }
    ReleaseSRWLockExclusive(&g_pending_lock);
    if (ok) logger::logf("iat: %s - packed exe (no %s in its import table): hook queued on the known slot 0x%08x",
                         what, func ? func : "ordinal", (unsigned)k->va);
    iat_packed_tick();   // a slot the stub filled before loading us (WSOCK32) goes in at once
    return ok;
}

void iat_packed_tick() {
    if (g_gave_up || g_left <= 0) return;   // called every 5 ms by the watcher: nothing to do almost always
    AcquireSRWLockExclusive(&g_pending_lock);
    int left = 0;
    for (int i = 0; i < g_npending; ++i) {
        Pending& p = g_pending[i];
        if (p.done) continue;
        HMODULE m = GetModuleHandleA(p.k->dll);
        void* real = m ? (void*)GetProcAddress(m, p.k->func ? p.k->func : (LPCSTR)(uintptr_t)p.k->ordinal) : nullptr;
        if (!readable_slot(p.k->va)) { ++left; continue; }
        void** slot = (void**)p.k->va;
        void* cur = *slot;
        if (!slot_ready(p.k, cur, real)) { ++left; continue; }
        *p.orig_out = cur;
        MemoryBarrier();
        DWORD op = 0;
        if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &op)) { *p.orig_out = nullptr; ++left; continue; }
        InterlockedExchangePointer(slot, p.new_fn);
        VirtualProtect(slot, sizeof(void*), op, &op);
        p.done = true;
        logger::logf("iat: %s - hooked on the packed exe's slot 0x%08x (was %p, the export is %p)",
                     p.what, (unsigned)p.k->va, cur, real);
    }
    if (left && GetTickCount() - g_pending_since > 60000) {
        g_gave_up = true;
        for (int i = 0; i < g_npending; ++i)
            if (!g_pending[i].done)
                logger::logf("iat: %s - slot 0x%08x never held the export (%p) in 60 s - left alone",
                             g_pending[i].what, (unsigned)g_pending[i].k->va, *(void**)g_pending[i].k->va);
    }
    InterlockedExchange(&g_left, left);
    ReleaseSRWLockExclusive(&g_pending_lock);
}

void* iat_peek(const char* dll_name, const char* func) {
    void** slot = func ? iat_slot_impl(dll_name, func, 0) : nullptr;
    if (!slot && func) {
        const KnownSlot* k = known_slot(dll_name, func, 0);
        if (k && readable_slot(k->va)) slot = (void**)k->va;
    }
    return slot ? *slot : nullptr;
}

void* iat_hook(const char* dll_name, const char* func, void* new_fn) {
    return func ? hook_slot(iat_slot_impl(dll_name, func, 0), new_fn) : nullptr;
}

void* iat_hook_ordinal(const char* dll_name, WORD ordinal, void* new_fn) {
    return hook_slot(iat_slot_impl(dll_name, nullptr, ordinal), new_fn);
}

}  // namespace patches
