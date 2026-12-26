// Entry for a shadGT HLE library built on its own for Ryty. The target defines RYTY_HLE_HEADER,
// RYTY_HLE_REGISTER (the library's RegisterLib) and RYTY_HLE_LOG (its log file name).

#include "core/loader/symbols_resolver.h"
#include "ryty_gpu/ryty_library.h"
#include RYTY_HLE_HEADER
#ifdef RYTY_GT4_MUSIC
#include <windows.h>
#include "ryty_gpu/gt4_music/gt7_menu_music.h"
#endif

void Ryty::RytyLibraryInitialize() {
    InitializeCommon(RYTY_HLE_LOG);
    Core::Loader::SymbolsResolver resolver;
    RYTY_HLE_REGISTER(&resolver);
    BindExports();
}

#ifdef RYTY_GT4_MUSIC
// FEAT-GT7-340: a hook in the game's code, so before the game runs and not at its first call in here.
extern "C" BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) Gt4Music::Install();
    return TRUE;
}
#endif
