/*
 * ps3recomp - the options overlay's DirectComposition attachment (the only
 * C++ of the overlay: dcomp.h declares overloads and references and has no C
 * binding). libs/video/ovl.c calls these from the overlay's own thread.
 *
 * A DirectComposition target on the game's top-level window with topmost =
 * TRUE composes its visual ABOVE the window's children -- above the child
 * "view" window that owns the game's 1280x720 flip swap chain, or above that
 * chain itself when it sits on the top-level window (display.ini present =
 * stretch) -- and DWM blends it with premultiplied alpha. The game's swap
 * chain and its pixels are never touched.
 *
 * One topmost target per window: a second CreateTargetForHwnd(topmost) on the
 * same HWND fails with DCOMPOSITION_ERROR_WINDOW_ALREADY_COMPOSED, so this
 * module is the window's only composition owner; anything else that wants a
 * composed layer has to become a visual of this tree.
 *
 * dcomp.dll is loaded at run time (Windows 8+): nothing is linked, and a
 * missing DLL is a logged fallback to the backbuffer host, not a crash. The
 * device, target and visual exist only while something is shown
 * (ovl_dcomp_attach .. ovl_dcomp_release): a run that never opens the menu
 * creates none.
 */
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dcomp.h>
#include <stdio.h>

struct ovl_dcomp {
    IDCompositionDevice* dev;
    IDCompositionTarget* target;
    IDCompositionVisual* visual;
};

typedef HRESULT (WINAPI *ovl_dcomp_create_fn)(IDXGIDevice*, REFIID, void**);

static ovl_dcomp_create_fn ovl_dcomp_entry(void)
{
    static ovl_dcomp_create_fn fn = nullptr;
    static int tried = 0;
    if (!tried) {
        tried = 1;
        HMODULE m = LoadLibraryA("dcomp.dll");
        fn = m ? (ovl_dcomp_create_fn)(void*)GetProcAddress(m, "DCompositionCreateDevice") : nullptr;
    }
    return fn;
}

extern "C" int ovl_dcomp_available(void) { return ovl_dcomp_entry() != nullptr; }

/* Device + topmost target on `top` + one visual showing `swapchain`, attached.
 * Returns the handle, or NULL (logged; *hr_out = the failing HRESULT). */
extern "C" void* ovl_dcomp_attach(void* top, void* swapchain, long* hr_out)
{
    if (hr_out) *hr_out = 0;
    ovl_dcomp_create_fn create = ovl_dcomp_entry();
    if (!create) { if (hr_out) *hr_out = (long)E_NOINTERFACE; return nullptr; }
    ovl_dcomp* d = new ovl_dcomp();
    HRESULT hr = create(nullptr, __uuidof(IDCompositionDevice), (void**)&d->dev);
    if (SUCCEEDED(hr)) hr = d->dev->CreateTargetForHwnd((HWND)top, TRUE, &d->target);
    if (SUCCEEDED(hr)) hr = d->dev->CreateVisual(&d->visual);
    if (SUCCEEDED(hr)) hr = d->visual->SetContent((IUnknown*)swapchain);
    if (SUCCEEDED(hr)) hr = d->target->SetRoot(d->visual);
    if (SUCCEEDED(hr)) hr = d->dev->Commit();
    if (FAILED(hr)) {
        if (hr_out) *hr_out = (long)hr;
        if (d->target) { d->target->SetRoot(nullptr); d->target->Release(); }
        if (d->visual) d->visual->Release();
        if (d->dev) { d->dev->Commit(); d->dev->Release(); }
        delete d;
        return nullptr;
    }
    return d;
}

/* Detach and free everything: DWM has nothing above the game's swap chain
 * again (it may go back to independent flip). */
extern "C" void ovl_dcomp_release(void* p)
{
    ovl_dcomp* d = (ovl_dcomp*)p;
    if (!d) return;
    if (d->target) { d->target->SetRoot(nullptr); d->dev->Commit(); d->target->Release(); }
    if (d->visual) d->visual->Release();
    if (d->dev) d->dev->Release();
    delete d;
}

/* Wait until DWM has composed what was committed (for screen grabs). */
extern "C" void ovl_dcomp_wait_composed(void* p)
{
    ovl_dcomp* d = (ovl_dcomp*)p;
    if (d && d->dev) d->dev->WaitForCommitCompletion();
}
#endif /* _WIN32 */
