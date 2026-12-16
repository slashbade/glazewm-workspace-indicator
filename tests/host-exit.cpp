#include "../glazewm-workspace-indicator.wh.cpp"
#include <exception>

// Use a real DLL so ExitProcess runs the mod's static destructors after
// Windows has stopped the worker threads. Turn a regression into a test
// failure without bringing up the Windows crash dialog.
extern "C" __declspec(dllexport) BOOL StartTestWorkers() {
    std::set_terminate([] { TerminateProcess(GetCurrentProcess(), 77); });
    if (!CreateWorkerEvents()) return FALSE;
    Wh_ModAfterInit();
    return !g_unloading && g_events;
}
