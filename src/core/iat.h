#ifndef COD1RELOADED_IAT_H
#define COD1RELOADED_IAT_H

#include <windows.h>

namespace patches {

// Redirect one import slot of the main EXE to new_fn. Returns the original function
// (call it to chain), or null when the EXE does not import it by name.
// Ordinal-only imports are skipped: there is no name to match.
void* iat_hook(const char* dll, const char* func, void* new_fn);

// Same, for an import the EXE binds by ordinal (WSOCK32.dll: CoDMP.exe names none of them).
void* iat_hook_ordinal(const char* dll, WORD ordinal, void* new_fn);

// What the slot holds right now (ours, the real export, or a third party's hook),
// or null when the EXE does not import it by name. Never writes.
void* iat_peek(const char* dll, const char* func);

// Steam's CoDMP.exe (what Siliconium runs on a Mac) is packed with PECompact 2: its
// import directory lists 4 kernel32 functions and the stub fills the real IAT itself,
// partly AFTER loading us. Once unpacked it is the same 1.5 image as the retail exe, so
// a few slots are known by address (SwapBuffers, WSOCK32 #17/#20). This queues a hook on
// such a slot; iat_packed_tick() installs it once the slot holds exactly the export
// (GetProcAddress) - or a hook of ours already installed there - and never writes
// otherwise. orig_out is set before the slot is swapped. False = not a known slot.
bool iat_hook_packed(const char* dll, const char* func, WORD ordinal, void* new_fn,
                     void** orig_out, const char* what);

// Watcher thread, ~1/s: installs the queued hooks whose slot is ready (60 s at most).
void iat_packed_tick();

}  // namespace patches

#endif
