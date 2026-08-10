#pragma once

// The dxgi.dll proxy mode.
//
// The same binary can be deployed two ways. As BeastOfReincarnationFix.asi behind the ASI
// loader (version.dll) it behaves exactly as it always has - that is still the default and
// nothing in this file runs. Copied into the game folder as dxgi.dll it becomes the DXGI
// front end itself: the game's static dxgi imports resolve to the exports in dxgiproxy.cpp,
// so the factory calls arrive here first and we decide who gets to see them next.
//
// Why that is worth having. With ReShade installed as its own dxgi.dll, nobody in the
// process decides the layer order - it falls out of who happened to be loaded first and
// which module each party resolved "dxgi.dll" to. That combination produces periodic 50-450
// ms present stalls once our Streamline frame generation is in the chain (without ReShade no
// stalls, without frame generation no stalls). In proxy mode WE own the dxgi.dll name, we
// choose the moment ReShade is loaded, and we can take ReShade out of the chain from the INI
// without moving a single file.
//
// Everything here is fail-safe by construction: if the system DLL cannot be loaded, if an
// export is missing or if ReShade64.dll is absent, the mode degrades to plain forwarding (or
// to no forwarding at all for the one entry point that is broken) and the game still starts.
namespace DxgiProxy
{
    // True when this module's own file name is dxgi.dll, i.e. the game is importing from us.
    // Answers false in ASI mode, where nothing in this translation unit has any effect.
    [[nodiscard]] bool Active();

    // Called from DllMain(DLL_PROCESS_ATTACH), before the Main thread is started. Detects the
    // mode, loads System32\dxgi.dll and chainloads ReShade64.dll. Everything it finds out is
    // buffered, because the log file does not exist yet - ReportStartup() writes it out.
    // Never throws and never fails the module load.
    void OnProcessAttach();

    // Called from Main() once the logger and the INI are up: flushes what OnProcessAttach
    // recorded, including the resulting layer chain.
    void ReportStartup();

    // The genuine System32\dxgi.dll, or nullptr when it could not be loaded. In proxy mode
    // this is the only trustworthy answer to "where is the real DXGI": our own module carries
    // the name dxgi.dll, so GetModuleHandleW(L"dxgi.dll") answers with us.
    [[nodiscard]] void* SystemModule();
}
