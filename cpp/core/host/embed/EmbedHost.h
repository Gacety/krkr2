#pragma once

class iWindowLayer;
class tTJSNI_Window;

namespace krkr::embed {
    using WindowFactory = iWindowLayer *(*)(tTJSNI_Window *);

    // Registered by libkrkr2_embed while an in-process embed session is active.
    // Storing the hook in core_environ_module lets both krkr2 and
    // libkrkr2_embed link cleanly with zero undefined or duplicate symbols.
    void SetWindowFactory(WindowFactory factory);
    bool Active();
    iWindowLayer *CreateGameWindow(tTJSNI_Window *owner);
} // namespace krkr::embed
