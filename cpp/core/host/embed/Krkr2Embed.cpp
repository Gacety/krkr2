#include "krkr2_embed.h"
#include "EmbedHost.h"

#include "tjsCommHead.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "Application.h"
#include "ApplicationSpecialPath.h"
#include "EventIntf.h"
#include "GraphicsLoadThread.h"
#include "HostDecls.h"
#include "HostFrame.h"
#include "HostLifecycle.h"
#include "InputDefinitions.h"
#include "InputModifiers.h"
#include "InputState.h"
#include "LaunchTarget.h"
#include "LocalHostServices.h"
#include "MainThreadMessageQueue.h"
#include "MsgI18n.h"
#include "MsgIntf.h"
#include "Platform.h"
#include "RenderHost.h"
#include "StorageIntf.h"
#include "SysInitImpl.h"
#include "SysInitIntf.h"
#include "TVPDialog.h"
#include "TexturePresentation.h"
#include "TimerIntf.h"
#include "VirtualClock.h"
#include "WaveMixer.h"
#include "WindowImpl.h"
#include "WindowIntf.h"
#include "WindowLayer.h"
#include "log/TVPInitLog.h"
#include "settings/Settings.h"

#if KRKR2_ENABLE_SDL3_HOST
#include "SdlGpu.h"
#endif

extern bool TVPHasActiveTransition();
extern bool TVPHasActiveVideoOverlay();
extern bool TVPHasFadingSoundBuffer();
extern bool TVPHasActiveWaveSoundCallbacks();

namespace {
    constexpr std::uint64_t kMaxNullAudioStepMs = 250u;
    constexpr std::int64_t kActiveWakeupMs = 16;

    void WriteError(char *errBuf, size_t errCap, const char *message) {
        if(!errBuf || errCap == 0)
            return;
        const char *text = message ? message : "unknown error";
        std::snprintf(errBuf, errCap, "%s", text);
    }

    tTVPMouseButton MapMouseButton(int32_t button) {
        switch(button) {
            case 1:
                return mbRight;
            case 2:
                return mbMiddle;
            case 3:
                return mbX1;
            case 4:
                return mbX2;
            default:
                return mbLeft;
        }
    }

    std::uint32_t MouseStateKey(tTVPMouseButton button) {
        switch(button) {
            case mbRight:
                return krkr::input::key::rightMouse;
            case mbMiddle:
                return krkr::input::key::middleMouse;
            case mbX1:
                return 0x05u;
            case mbX2:
                return 0x06u;
            default:
                return krkr::input::key::leftMouse;
        }
    }

    std::optional<tTVPMouseButton> ButtonFromStateKey(std::uint32_t key) {
        switch(key) {
            case krkr::input::key::leftMouse:
                return mbLeft;
            case krkr::input::key::rightMouse:
                return mbRight;
            case krkr::input::key::middleMouse:
                return mbMiddle;
            case 0x05u:
                return mbX1;
            case 0x06u:
                return mbX2;
            default:
                return std::nullopt;
        }
    }

    std::uint32_t CurrentShiftFlags(int32_t extra = 0) {
        return krkr::input::legacyShiftFlags(krkr::input::sharedState()) |
            static_cast<std::uint32_t>(extra);
    }

    class EmbedWindow;
} // namespace

struct Krkr2EmbedSession {
    std::unique_ptr<krkr::host::LocalServices> services;
    std::vector<std::shared_ptr<EmbedWindow>> windows;
    EmbedWindow *modal = nullptr;
    EmbedWindow *focused = nullptr;
    bool startedWindow = false;
    bool ending = false;
    bool paused = false;
    bool muteAudio = false;
    bool clockInitialized = false;
    bool frameAvailable = false;
    uint64_t lastGameTimeMs = 0;
    int32_t exitCode = 0;

    [[nodiscard]] bool Live() const { return !windows.empty(); }
    [[nodiscard]] EmbedWindow *Main() const;
    [[nodiscard]] EmbedWindow *Target() const {
        return modal ? modal : Main();
    }
    void PruneClosedWindows();
};

namespace {
    Krkr2EmbedSession *gSession = nullptr;

    class EmbedWindow final : public iWindowLayer {
    public:
        explicit EmbedWindow(tTJSNI_Window *owner) : native(owner) {}

        [[nodiscard]] bool Live() const { return native != nullptr; }

        [[nodiscard]] bool HasPixels() const {
            return frameWidth > 0 && frameHeight > 0 &&
                (directFramePtr != nullptr || !rgba.empty());
        }

        [[nodiscard]] const uint8_t *FrameData() const {
            return directFramePtr ? directFramePtr : rgba.data();
        }

        // Downloads a newly submitted GPU snapshot (if any) into the owned
        // top-down RGBA8 buffer. Returns true when a new frame was produced
        // since the last MaterializeFrame() call.
        bool MaterializeFrame() {
#if KRKR2_ENABLE_SDL3_HOST
            if(pendingFrame) {
                directFramePtr = nullptr;
                if(!snapshot)
                    throw std::runtime_error(
                        "Embed frame snapshot is missing");
                if(!snapshot->DownloadFrame())
                    throw std::runtime_error("Embed frame download failed");
                const auto presentation = snapshot->GetPresentationFrame();
                const auto *img =
                    std::get_if<krkr::render::RGBAFrame>(&presentation);
                if(!img)
                    throw std::runtime_error(
                        "Embed host requires a software RGBA frame");
                pendingFrame = false;
                if(!img->width || !img->height)
                    return false;
                const std::size_t rowBytes = std::size_t(img->width) * 4u;
                if(!img->readRow && img->pixels &&
                   img->pitch == static_cast<std::ptrdiff_t>(rowBytes)) {
                    // Zero-copy fast path: snapshot is owned by EmbedWindow
                    // and remains valid until the next engine call.
                    directFramePtr = static_cast<const uint8_t *>(img->pixels);
                    frameWidth = img->width;
                    frameHeight = img->height;
                    frameDirty = false;
                    return true;
                }
                if(SavePixels(presentation)) {
                    frameDirty = false;
                    return true;
                }
                return false;
            }
#endif
            const bool wasDirty = frameDirty;
            frameDirty = false;
            return wasDirty;
        }

        bool SavePixels(const krkr::render::TextureFrame &presentation) {
            directFramePtr = nullptr;
            const auto *img =
                std::get_if<krkr::render::RGBAFrame>(&presentation);
            if(!img)
                throw std::runtime_error(
                    "Embed host requires a software RGBA frame");
            if(!img->width || !img->height)
                return false;
            const std::size_t rowBytes = std::size_t(img->width) * 4u;
            const std::size_t totalBytes = rowBytes * img->height;
            if(rgba.size() != totalBytes)
                rgba.resize(totalBytes);
            if(!img->readRow && img->pixels &&
               img->pitch == static_cast<std::ptrdiff_t>(rowBytes)) {
                std::memcpy(rgba.data(), img->pixels, totalBytes);
            } else {
                for(unsigned y = 0; y < img->height; ++y)
                    std::memcpy(rgba.data() + rowBytes * y, img->Row(y),
                                rowBytes);
            }
            frameWidth = img->width;
            frameHeight = img->height;
            return true;
        }

        void SetPaintBoxSize(tjs_int w, tjs_int h) override {
            if(w <= 0 || h <= 0)
                return;
            width = w;
            height = h;
        }

        bool GetFormEnabled() override { return Live() && visible; }

        void SetDefaultMouseCursor() override {}
        void GetCursorPos(tjs_int &x, tjs_int &y) override {
            x = mouseX;
            y = mouseY;
        }
        void SetCursorPos(tjs_int x, tjs_int y) override {
            mouseX = x;
            mouseY = y;
        }
        void SetHintText(const ttstr &text) override { hint = text; }
        void SetAttentionPoint(tjs_int, tjs_int, const tTVPFont *) override {}
        void ZoomRectangle(tjs_int &left, tjs_int &top, tjs_int &right,
                           tjs_int &bottom) override {
            (void)left;
            (void)top;
            (void)right;
            (void)bottom;
        }
        void BringToFront() override {}

        void ShowWindowAsModal() override {
            if(gSession && gSession->modal == this)
                TVPThrowExceptionMessage(TJS_W("Window is already modal"));
            if(gSession)
                gSession->modal = this;
        }

        bool GetVisible() override { return visible; }
        void SetVisible(bool value) override {
            if(visible == value)
                return;
            visible = value;
            if(!visible)
                QueueCancellation();
            if(native)
                TVPPostInputEvent(
                    new tTVPOnWindowActivateEvent(native, visible));
        }

        const char *GetCaption() override { return caption.c_str(); }
        void SetCaption(const std::string &value) override { caption = value; }

        void SetWidth(tjs_int value) override { SetSize(value, height); }
        void SetHeight(tjs_int value) override { SetSize(width, value); }
        void SetSize(tjs_int w, tjs_int h) override {
            if(w > 0)
                width = w;
            if(h > 0)
                height = h;
        }
        void GetSize(tjs_int &w, tjs_int &h) override {
            w = width;
            h = height;
        }
        [[nodiscard]] tjs_int GetWidth() const override { return width; }
        [[nodiscard]] tjs_int GetHeight() const override { return height; }
        void GetWinSize(tjs_int &w, tjs_int &h) override {
            w = width * ZoomNumer / ZoomDenom;
            h = height * ZoomNumer / ZoomDenom;
        }
        void SetZoom(tjs_int numer, tjs_int denom) override {
            if(numer <= 0 || denom <= 0)
                TVPThrowExceptionMessage(
                    TJS_W("Window zoom must be positive"));
            ZoomNumer = numer;
            ZoomDenom = denom;
        }

        void UpdateDrawBuffer(iTVPTexture2D *source) override {
            if(!source)
                return;
#if KRKR2_ENABLE_SDL3_HOST
            if(auto *hybrid =
                   dynamic_cast<krkr::sdl::gpu::HybridTexture *>(source);
               hybrid && hybrid->SnapshotFrame(snapshot)) {
                directFramePtr = nullptr;
                pendingFrame = true;
                ++frameSerial;
                return;
            }
            pendingFrame = false;
#endif
            auto presentation = source->GetSoftwarePresentationFrame();
            if(SavePixels(presentation)) {
                ++frameSerial;
                frameDirty = true;
            }
        }

        void InvalidateClose() override {
            native = nullptr;
            directFramePtr = nullptr;
            rgba.clear();
            frameWidth = 0;
            frameHeight = 0;
            frameDirty = false;
            leftPressed = false;
#if KRKR2_ENABLE_SDL3_HOST
            snapshot.reset();
            pendingFrame = false;
#endif
        }

        bool GetWindowActive() override { return GetFormEnabled(); }

        void Close() override {
            if(!Live() || closePending)
                return;
            auto *owner = native->GetOwnerNoAddRef();
            tTJSVariant canClose(true);
            static ttstr eventName(TJS_W("onCloseQuery"));
            closePending = true;
            try {
                TVPPostEvent(owner, owner, eventName, 0, TVP_EPT_IMMEDIATE, 1,
                             &canClose);
            } catch(...) {
                closePending = false;
                throw;
            }
            closePending = false;
        }

        void OnCloseQueryCalled(bool allowed) override {
            if(!closePending)
                return;
            closePending = false;
            if(allowed && native) {
                auto *owner = native->GetOwnerNoAddRef();
                owner->Invalidate(0, nullptr, nullptr, owner);
            }
        }

        void InternalKeyDown(tjs_uint16 key, tjs_uint32 shift) override {
            if(native)
                TVPPostInputEvent(
                    new tTVPOnKeyDownInputEvent(native, key, shift));
        }
        void OnKeyUp(tjs_uint16 key, int shift) override {
            if(native)
                TVPPostInputEvent(
                    new tTVPOnKeyUpInputEvent(native, key, shift));
        }
        void OnKeyPress(tjs_uint16 key, int, bool, bool) override {
            if(native)
                TVPPostInputEvent(new tTVPOnKeyPressInputEvent(native, key));
        }

        tTVPImeMode GetDefaultImeMode() const override { return imDisable; }
        void SetDefaultImeMode(tTVPImeMode, bool) override {}
        void SetImeMode(tTVPImeMode) override {}
        void ResetImeMode() override {}

        void UpdateWindow(tTVPUpdateType) override {
            if(!native)
                return;
            native->NotifyWindowExposureToLayer(tTVPRect(0, 0, width, height));
            native->RequestUpdate();
            TVPDeliverWindowUpdateEvents();
        }

        void SetVisibleFromScript(bool value) override { SetVisible(value); }
        void SetUseMouseKey(bool value) override { mouseKeysEnabled = value; }
        [[nodiscard]] bool GetUseMouseKey() const override {
            return mouseKeysEnabled;
        }
        void ResetMouseVelocity() override {}
        void ResetTouchVelocity(tjs_int) override {}
        bool GetMouseVelocity(float &x, float &y,
                              float &speed) const override {
            x = y = speed = 0;
            return false;
        }
        void TickBeat() override {}

        void RequestClose() {
            if(!GetFormEnabled() || closePending)
                return;
            closePending = true;
            TVPPostInputEvent(new tTVPOnCloseInputEvent(native));
        }

        void QueueCancellation() {
            leftPressed = false;
            if(native)
                TVPPostInputEvent(new tTVPOnMouseUpInputEvent(
                    native, mouseX, mouseY, mbLeft, 0, true));
        }

        void ReleaseAllInput() {
            leftPressed = false;
            if(!native)
                return;
            for(auto key : krkr::input::sharedState().releaseAll()) {
                if(const auto button = ButtonFromStateKey(key)) {
                    TVPPostInputEvent(new tTVPOnMouseUpInputEvent(
                        native, mouseX, mouseY, *button, CurrentShiftFlags(),
                        true));
                } else if(key != VK_PADANY) {
                    TVPPostInputEvent(new tTVPOnKeyUpInputEvent(
                        native, key, CurrentShiftFlags(), true));
                }
            }
        }

        tTJSNI_Window *native;
#if KRKR2_ENABLE_SDL3_HOST
        std::unique_ptr<krkr::sdl::gpu::Texture> snapshot;
        bool pendingFrame = false;
#endif
        std::vector<uint8_t> rgba;
        const uint8_t *directFramePtr = nullptr;
        uint32_t frameWidth = 0;
        uint32_t frameHeight = 0;
        uint64_t frameSerial = 0;
        bool frameDirty = false;
        std::string caption = "krkr2";
        ttstr hint;
        tjs_int width = 640;
        tjs_int height = 480;
        tjs_int mouseX = 0;
        tjs_int mouseY = 0;
        bool visible = true;
        bool pointerInside = false;
        bool leftPressed = false;
        bool mouseKeysEnabled = false;
        bool closePending = false;
    };

    iWindowLayer *CreateEmbedGameWindow(tTJSNI_Window *owner) {
        if(!gSession)
            return nullptr;
        auto window = std::make_shared<EmbedWindow>(owner);
        gSession->windows.push_back(window);
        gSession->startedWindow = true;
        if(!gSession->focused)
            gSession->focused = window.get();
        return window.get();
    }

    bool CheckSessionDone(Krkr2EmbedSession *session) {
        if(session->ending || TVPTerminated ||
           (Application && Application->IsTarminate()) || !session->Live()) {
            session->ending = true;
            session->exitCode = TVPTerminateCode;
            return true;
        }
        return false;
    }

    std::int64_t ComputeNextWakeupMs(const Krkr2EmbedSession *session) {
        if(session->paused)
            return -1;
        if(TVPHasPendingEvents() ||
           krkr::event::MainThreadMessages().HasPending())
            return 0;
        if(TVPProcessContinuousHandlerEventFlag ||
           TVPHasContinuousEventHandlers() || TVPHasActiveTransition() ||
           TVPHasActiveVideoOverlay() || TVPHasFadingSoundBuffer() ||
           TVPHasActiveWaveSoundCallbacks())
            return kActiveWakeupMs;
        if(Application && Application->GetAsyncImageLoader() &&
           Application->GetAsyncImageLoader()->HasPendingWork())
            return kActiveWakeupMs;
        return TVPGetNextVirtualTimerDelayMs();
    }

    void TeardownSession(Krkr2EmbedSession *session) {
        if(gSession == session) {
            TVPSystemUninit();
            krkr::embed::SetWindowFactory(nullptr);
            gSession = nullptr;
            ApplicationSpecialPath::SetEmbedSaveDirectory({});
#if KRKR2_ENABLE_SDL3_HOST
            krkr::sdl::gpu::ResetSharedDevice();
#endif
        }
        delete session;
    }
} // namespace

EmbedWindow *Krkr2EmbedSession::Main() const {
    for(const auto &window : windows)
        if(window->Live() && window->native->IsMainWindow())
            return window.get();
    return windows.empty() ? nullptr : windows.back().get();
}

void Krkr2EmbedSession::PruneClosedWindows() {
    windows.erase(std::remove_if(windows.begin(), windows.end(),
                                 [](const auto &window) {
                                     return !window->Live();
                                 }),
                  windows.end());
    if(modal && !modal->Live())
        modal = nullptr;
    if(focused && !focused->Live())
        focused = nullptr;
}

extern "C" {

KRKR2_EMBED_API uint32_t krkr2_embed_abi_version(void) {
    return KRKR2_EMBED_ABI_VERSION;
}

KRKR2_EMBED_API Krkr2EmbedSession *krkr2_embed_create(
    const Krkr2EmbedConfig *config, char *err_buf, size_t err_cap) {
    if(gSession != nullptr) {
        WriteError(err_buf, err_cap, "krkr2 embed session already active");
        return nullptr;
    }
    if(!config || config->struct_size < sizeof(Krkr2EmbedConfig)) {
        WriteError(err_buf, err_cap, "invalid Krkr2EmbedConfig struct_size");
        return nullptr;
    }
    if(!config->game_target || config->game_target[0] == '\0') {
        WriteError(err_buf, err_cap, "game_target is required");
        return nullptr;
    }

    auto session = std::make_unique<Krkr2EmbedSession>();
    session->muteAudio = config->mute_audio;

    try {
        TVPInitLogging({});
        TVPRedirectLogsToStderr();
        TVPSetModalDialogsSuppressed(true);

        const auto resolved = krkr::launch::ResolveTarget(
            std::filesystem::u8path(config->game_target));
        const std::filesystem::path gameDir =
            std::filesystem::is_directory(resolved)
                ? resolved
                : resolved.parent_path();

        std::string saveDir;
        if(config->save_dir && config->save_dir[0] != '\0') {
            saveDir = config->save_dir;
            std::error_code ec;
            std::filesystem::create_directories(
                std::filesystem::u8path(saveDir), ec);
            ApplicationSpecialPath::SetEmbedSaveDirectory(saveDir);
        } else {
            const auto defaultSave = gameDir / "savedata";
            std::error_code ec;
            std::filesystem::create_directories(defaultSave, ec);
            saveDir = defaultSave.generic_u8string();
            ApplicationSpecialPath::SetEmbedSaveDirectory({});
        }

        if(config->log_dir && config->log_dir[0] != '\0') {
            std::error_code ec;
            std::filesystem::create_directories(
                std::filesystem::u8path(config->log_dir), ec);
            TVPSetCommandLine(TJS_W("-log-dir"), ttstr(config->log_dir));
        }

        auto settings = std::make_shared<krkr::settings::Settings>();
        settings->launch.game = resolved;
        if(config->user_language && config->user_language[0] != '\0')
            settings->locale.userLanguage = config->user_language;
        if(config->default_font && config->default_font[0] != '\0')
            settings->font.defaultFont = config->default_font;
        settings->font.forceDefaultFont = config->force_default_font;
        krkr::settings::SetActiveSettings(settings);

        session->services =
            std::make_unique<krkr::host::LocalServices>(saveDir);
        krkr::host::RequireWritableStorage();
        krkr::render::RequireGpuBackend();

        gSession = session.get();
        krkr::embed::SetWindowFactory(&CreateEmbedGameWindow);

        TVPMainThreadID = std::this_thread::get_id();
        krkr::virtualclock::Enable(0);
        if(session->muteAudio)
            TVPUseNullAudioRenderer();

        {
            const auto &configuredLanguage = settings->locale.userLanguage;
            krkr::i18n::SetLanguage(configuredLanguage.empty()
                                        ? TVPGetCurrentLanguage()
                                        : configuredLanguage);
        }

        Application->StartApplication(ttstr(resolved.generic_u8string()));

        if(session->Live()) {
            TVPOnHostForeground();
        } else if(!Application->IsTarminate() && !TVPTerminated) {
            throw std::runtime_error(
                "krkr2 embed startup created no game window");
        } else {
            session->ending = true;
            session->exitCode = TVPTerminateCode;
        }

        return session.release();
    } catch(const std::exception &error) {
        WriteError(err_buf, err_cap, error.what());
    } catch(...) {
        WriteError(err_buf, err_cap, "unknown exception creating krkr2 session");
    }

    if(gSession == session.get())
        TeardownSession(session.release());
    else
        ApplicationSpecialPath::SetEmbedSaveDirectory({});
    return nullptr;
}

KRKR2_EMBED_API int32_t krkr2_embed_step(
    Krkr2EmbedSession *session, uint64_t game_time_ms,
    Krkr2EmbedStepResult *out_result, char *err_buf, size_t err_cap) {
    if(!session || session != gSession) {
        WriteError(err_buf, err_cap, "invalid krkr2 embed session");
        return -1;
    }
    if(!out_result || out_result->struct_size < sizeof(Krkr2EmbedStepResult)) {
        WriteError(err_buf, err_cap, "invalid Krkr2EmbedStepResult struct_size");
        return -1;
    }

    out_result->has_new_frame = false;
    out_result->done = false;
    out_result->audio_active = false;
    out_result->exit_code = session->exitCode;
    out_result->next_wakeup_ms = -1;

    if(!session->clockInitialized) {
        session->lastGameTimeMs = game_time_ms;
        session->clockInitialized = true;
    }

    if(CheckSessionDone(session)) {
        out_result->done = true;
        out_result->exit_code = session->exitCode;
        return 0;
    }

    if(session->paused) {
        session->lastGameTimeMs = game_time_ms;
        out_result->next_wakeup_ms = -1;
        return 0;
    }

    try {
        const std::uint64_t rawDelta = (game_time_ms > session->lastGameTimeMs)
            ? (game_time_ms - session->lastGameTimeMs)
            : 0u;
        session->lastGameTimeMs = game_time_ms;

        if(rawDelta > 0) {
            // Advance virtual clock to the exact host game_time_ms so timers
            // never miss deadlines after long event-driven idle sleeps.
            std::uint64_t remaining = rawDelta;
            while(remaining > 0) {
                const std::uint32_t stepMs = static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(remaining, 0x7fffffffu));
                krkr::virtualclock::Advance(stepMs);
                remaining -= stepMs;
            }
            if(session->muteAudio) {
                const std::uint32_t audioMs = static_cast<std::uint32_t>(
                    std::min(rawDelta, kMaxNullAudioStepMs));
                TVPAdvanceNullAudio(audioMs);
            }
        }
        TVPAdvanceVirtualTimers();
        TVPUpdateEngineFrame();

        session->PruneClosedWindows();
        if(CheckSessionDone(session)) {
            out_result->done = true;
            out_result->exit_code = session->exitCode;
            out_result->next_wakeup_ms = -1;
            return 0;
        }

        if(auto *target = session->Target()) {
            if(target->MaterializeFrame()) {
                out_result->has_new_frame = true;
                session->frameAvailable = true;
            }
        }

        out_result->audio_active = !session->muteAudio && !session->paused;
        out_result->next_wakeup_ms = ComputeNextWakeupMs(session);
        return 0;
    } catch(const std::exception &error) {
        WriteError(err_buf, err_cap, error.what());
        return -1;
    } catch(...) {
        WriteError(err_buf, err_cap, "unknown exception stepping krkr2 session");
        return -1;
    }
}

KRKR2_EMBED_API int32_t krkr2_embed_send_input(
    Krkr2EmbedSession *session, int32_t kind, int32_t x, int32_t y,
    int32_t button_or_key, int32_t delta_or_shift) {
    if(!session || session != gSession)
        return -1;
    auto *target = session->Target();
    if(!target || !target->Live())
        return -1;
    tTJSNI_Window *native = target->native;

    switch(kind) {
        case KRKR2_EMBED_INPUT_POINTER_MOVE: {
            target->mouseX = x;
            target->mouseY = y;
            if(!target->pointerInside) {
                target->pointerInside = true;
                TVPPostInputEvent(new tTVPOnMouseEnterInputEvent(native));
            }
            TVPPostInputEvent(new tTVPOnMouseMoveInputEvent(
                native, x, y, CurrentShiftFlags(delta_or_shift)));
            return 0;
        }
        case KRKR2_EMBED_INPUT_POINTER_DOWN: {
            target->mouseX = x;
            target->mouseY = y;
            if(!target->pointerInside) {
                target->pointerInside = true;
                TVPPostInputEvent(new tTVPOnMouseEnterInputEvent(native));
            }
            const tTVPMouseButton button = MapMouseButton(button_or_key);
            const std::uint32_t stateKey = MouseStateKey(button);
            krkr::input::sharedState().press(stateKey);
            if(button == mbLeft)
                target->leftPressed = true;
            TVPPostInputEvent(new tTVPOnMouseDownInputEvent(
                native, x, y, button, CurrentShiftFlags(delta_or_shift)));
            return 0;
        }
        case KRKR2_EMBED_INPUT_POINTER_UP: {
            target->mouseX = x;
            target->mouseY = y;
            const tTVPMouseButton button = MapMouseButton(button_or_key);
            const std::uint32_t stateKey = MouseStateKey(button);
            krkr::input::sharedState().release(stateKey);
            const std::uint32_t flags = CurrentShiftFlags(delta_or_shift);
            if(button == mbLeft) {
                if(target->pointerInside && target->leftPressed) {
                    if(delta_or_shift & TVP_SS_DOUBLE)
                        TVPPostInputEvent(
                            new tTVPOnDoubleClickInputEvent(native, x, y));
                    else
                        TVPPostInputEvent(
                            new tTVPOnClickInputEvent(native, x, y));
                }
                target->leftPressed = false;
            }
            TVPPostInputEvent(new tTVPOnMouseUpInputEvent(
                native, x, y, button, flags, false));
            return 0;
        }
        case KRKR2_EMBED_INPUT_KEY_DOWN: {
            if(button_or_key < 0)
                return -1;
            const auto key = static_cast<tjs_uint>(button_or_key);
            krkr::input::sharedState().press(key);
            TVPPostInputEvent(new tTVPOnKeyDownInputEvent(
                native, key, CurrentShiftFlags(delta_or_shift)));
            return 0;
        }
        case KRKR2_EMBED_INPUT_KEY_UP: {
            if(button_or_key < 0)
                return -1;
            const auto key = static_cast<tjs_uint>(button_or_key);
            krkr::input::sharedState().release(key);
            TVPPostInputEvent(new tTVPOnKeyUpInputEvent(
                native, key, CurrentShiftFlags(delta_or_shift)));
            return 0;
        }
        case KRKR2_EMBED_INPUT_WHEEL: {
            target->mouseX = x;
            target->mouseY = y;
            if(delta_or_shift != 0)
                TVPPostInputEvent(new tTVPOnMouseWheelInputEvent(
                    native, CurrentShiftFlags(), delta_or_shift, x, y));
            return 0;
        }
        case KRKR2_EMBED_INPUT_FOCUS: {
            const bool focused = (button_or_key != 0);
            if(!focused)
                target->ReleaseAllInput();
            TVPPostInputEvent(
                new tTVPOnWindowActivateEvent(native, focused));
            return 0;
        }
        case KRKR2_EMBED_INPUT_POINTER_LEAVE: {
            if(target->pointerInside) {
                target->pointerInside = false;
                TVPPostInputEvent(new tTVPOnMouseLeaveInputEvent(native));
            }
            return 0;
        }
        default:
            return -1;
    }
}

KRKR2_EMBED_API int32_t krkr2_embed_set_paused(
    Krkr2EmbedSession *session, bool paused) {
    if(!session || session != gSession)
        return -1;
    if(session->paused == paused)
        return 0;
    session->paused = paused;
    if(paused)
        TVPOnHostBackground();
    else
        TVPOnHostForeground();
    return 0;
}

KRKR2_EMBED_API int32_t krkr2_embed_request_close(
    Krkr2EmbedSession *session) {
    if(!session || session != gSession)
        return -1;
    if(auto *target = session->Target()) {
        target->RequestClose();
        return 0;
    }
    session->ending = true;
    return 0;
}

KRKR2_EMBED_API bool krkr2_embed_take_frame(
    Krkr2EmbedSession *session, Krkr2EmbedFrame *out_frame) {
    if(!session || session != gSession || !out_frame)
        return false;
    if(!session->frameAvailable)
        return false;
    auto *target = session->Target();
    if(!target || !target->HasPixels())
        return false;
    out_frame->rgba = target->FrameData();
    out_frame->width = target->frameWidth;
    out_frame->height = target->frameHeight;
    out_frame->stride_bytes = target->frameWidth * 4u;
    session->frameAvailable = false;
    return true;
}

KRKR2_EMBED_API void krkr2_embed_destroy(Krkr2EmbedSession *session) {
    if(!session)
        return;
    TeardownSession(session);
}

} // extern "C"
