#ifndef SRMRENDERER_H
#define SRMRENDERER_H

#include <CZ/Core/CZLogger.h>
#include <CZ/Core/CZSpFd.h>
#include <CZ/Core/CZWeak.h>
#include <CZ/Core/CZPresentationTime.h>
#include <CZ/skia/core/SkPoint.h>
#include <CZ/skia/core/SkRect.h>
#include <CZ/SRM/SRMScanout.h>
#include <CZ/SRM/SRMPropertyBlob.h>
#include <CZ/Ream/Ream.h>

#include <atomic>
#include <condition_variable>
#include <future>
#include <mutex>
#include <optional>
#include <memory>
#include <semaphore>
#include <thread>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <gbm.h>

class CZ::SRMRenderer final : SRMObject
{
public:
    enum AtomicChange
    {
        CHCursorVisibility = 1 << 0,
        CHCursorPosition   = 1 << 1,
        CHCursorBuffer     = 1 << 2,
        CHGammaLUT         = 1 << 3,
        CHContentType      = 1 << 4
    };

    enum Strategy
    {
        Self,
        Prime,
        Dumb // Used by the raster GAPI and as a Prime fallback
    };

    enum class CursorAPI
    {
        None,
        Atomic,
        Legacy
    };

    // A buffer presented directly (SRMConnector::setScanout()), shared by the frames that present
    // it (e.g. a cursor-only commit re-presents the current one)
    struct ScanoutSlot
    {
        std::shared_ptr<RDRMFramebuffer> fb;
        SkRect src; // Never empty (resolved from SRMScanout)
        SkIRect dst;
        UInt64 id;
        bool released { false }; // scanoutReleased() already called
    };

    // The primary plane's SRC/CRTC rects
    struct PlaneRect
    {
        SkRect src;
        SkIRect dst;
        bool operator==(const PlaneRect &other) const noexcept { return src == other.src && dst == other.dst; }
    };

    struct Frame
    {
        SRMRenderer *rend;
        CZPresentationTime info;
        std::shared_ptr<ScanoutSlot> scanout; // Null: a swapchain image
    };

    struct Swapchain
    {
        UInt32 i {};
        UInt32 age {};
        UInt32 frame { 0 };
        UInt32 n { 2 };

        void advanceAge() noexcept
        {
            if (++i == n) i = 0;
            age = frame < n ? 0 : n;
            if (frame < n) frame++;
        }

        void resetAge() noexcept
        {
            frame = i = age = 0;
        }

        auto fb() const noexcept { return fbs[i]; }
        auto image() const noexcept { return images[i]; }
        auto surface() const noexcept { return surfaces[i]; }
        auto primeImage() const noexcept { return primeImages[i]; }
        auto primeSurface() const noexcept { return primeSurfaces[i]; }
        auto dumbBuffer() const noexcept { return dumbBuffers[i]; }

        std::vector<std::shared_ptr<RDRMFramebuffer>> fbs;
        std::vector<std::shared_ptr<RImage>> images;
        std::vector<std::shared_ptr<RSurface>> surfaces;
        std::vector<std::shared_ptr<RImage>> primeImages;
        std::vector<std::shared_ptr<RSurface>> primeSurfaces;
        std::vector<std::shared_ptr<RDumbBuffer>> dumbBuffers;
    };

    static std::string_view StrategyString(Strategy strategy) noexcept
    {
        static const std::array<std::string_view, 5> str { "Self", "Prime", "Dumb", "Copy", "Raster" };
        return str[strategy];
    }

    static std::unique_ptr<SRMRenderer> Make(SRMConnector *connector, const SRMConnectorInterface *iface, void *ifaceData) noexcept;
    SRMRenderer(SRMConnector *connector, const SRMConnectorInterface *iface, void *ifaceData) noexcept;
    ~SRMRenderer() noexcept;

    bool init() noexcept;
    void unit() noexcept;
    void initContentType() noexcept;
    void initGamma() noexcept;
    void initCursor() noexcept;
    bool applyCrtcMode() noexcept;

    bool startRenderThread() noexcept;

    bool initSwapchain() noexcept;
    bool initSwapchainSelf() noexcept;
    bool initSwapchainPrime() noexcept;
    bool initSwapchainDumb() noexcept;

    bool flipPage() noexcept;
    bool flipPageSelf() noexcept;
    bool flipPagePrime() noexcept;
    bool flipPageDumb() noexcept;

    static void PageFlipHandler(Int32 fd, UInt32 seq, UInt32 sec, UInt32 usec, void *data) noexcept;
    void waitForRepaintRequest() noexcept;
    bool waitPendingPageFlip(int iterLimit) noexcept;

    // Removes a frame from frameQueue and disarms it. All frameQueue
    // mutations happen under device()->m_pageFlipMutex so flip dispatch
    // never walks the queue while it is being modified.
    std::list<Frame>::iterator eraseFrame(std::list<Frame>::iterator it) noexcept;

    // @scanout: the buffer presented directly by fb (null: a swapchain image)
    void commit(std::shared_ptr<RDRMFramebuffer> fb, bool notify, std::shared_ptr<ScanoutSlot> scanout = {}) noexcept;

    // Adds the current paint event to a "to be presented" frame queue
    std::list<Frame>::iterator enqueueCurrentFrame(CZBitset<CZPresentationTime::Flags> flags, std::shared_ptr<ScanoutSlot> scanout) noexcept;

    /* Direct scanout (SRMConnector::setScanout()) */

    SRMScanoutResult checkScanout(const SRMScanout &scanout) const noexcept;
    SRMScanoutResult setScanout(SRMScanout &&scanout) noexcept;

    // Commits the buffer accepted by setScanout() in the paint callback that just returned
    void presentScanout() noexcept;

    // The rects presenting the whole mode, and the ones of @scanout (its empty rects resolved)
    PlaneRect fullPrimaryRect() const noexcept;
    PlaneRect scanoutRect(const SRMScanout &scanout) const noexcept;

    // Calls scanoutReleased() once per slot. Call with device()->m_pageFlipMutex locked.
    void releaseSlot(const std::shared_ptr<ScanoutSlot> &slot) noexcept;

    // A flip showing @slot (null: a swapchain image) completed: releases the slots no longer shown.
    // Call with device()->m_pageFlipMutex locked.
    void slotPresented(const std::shared_ptr<ScanoutSlot> &slot) noexcept;

    // Releases every slot (the primary plane no longer reads them, e.g. after a modeset)
    void releaseAllSlots() noexcept;

    // "#id WxH FORMAT MODIFIER", for logs
    static std::string SlotString(const ScanoutSlot &slot) noexcept;

    bool rendRender() noexcept;
    bool rendUpdateMode() noexcept;
    bool rendSuspend() noexcept;
    bool rendResume() noexcept;

    // Appends AtomicChange flags to req
    // @rect: if not null, the primary plane's SRC/CRTC rects are set too
    void atomicReqAppendChanges(std::shared_ptr<SRMAtomicRequest> req, std::shared_ptr<RDRMFramebuffer> fb, const PlaneRect *rect = nullptr) noexcept;
    void atomicReqAppendPrimaryPlane(std::shared_ptr<SRMAtomicRequest> req, std::shared_ptr<RDRMFramebuffer> fb, const PlaneRect *rect = nullptr) noexcept;
    void atomicReqAppendDisable(std::shared_ptr<SRMAtomicRequest> req) noexcept;

    void logInfo() noexcept;

    SRMDevice *device() const noexcept;
    std::thread::id threadId;

    SRMConnector *conn;
    CZBitset<AtomicChange> atomicChanges;

    CZLogger log;
    CZLogger logAtomic;
    CZLogger logLegacy;
    CZLogger logScanout; // Direct scanout: transitions and refusals (debug), every frame (trace)

    Strategy strategy;

    struct Cursor
    {
        std::shared_ptr<RGBMBo> bo;
        std::shared_ptr<RDRMFramebuffer> fb;
    } cursor[2] {};
    Int32 cursorI { 1 };
    SkIPoint cursorPos {};
    CursorAPI cursorAPI { CursorAPI::None };
    bool cursorVisible { false };

    SRMCrtc *crtc {};
    SRMEncoder *encoder {};
    SRMPlane *primaryPlane {};
    SRMPlane *cursorPlane {};

    bool currentVSync { true };
    bool firstPageFlip { true };

    // Armed before a flip is committed, cleared by PageFlipHandler (or by
    // a lost-event recovery) under device()->m_pageFlipMutex. Waiters poll
    // the DRM fd together with m_flipEventFd, which PageFlipHandler writes
    // under the same mutex so a completion dispatched by a peer render
    // thread can't be slept through (see waitPendingPageFlip()).
    std::atomic<bool> pendingPageFlip { false };
    CZSpFd m_flipEventFd;

    bool pendingRepaint { false };
    bool rendering { false };
    bool isDead { false };

    CZSpFd inFence {};

    std::shared_ptr<const RGammaLUT> gammaLUT;
    std::shared_ptr<SRMPropertyBlob> gammaBlob;

    std::binary_semaphore repaintSemaphore { 0 };
    std::atomic<bool> repaintWakePending { false };
    std::recursive_mutex propsMutex; // Protect stuff like cursor and gamma updates
    std::unique_ptr<SkRegion> m_damage;
    RFormat m_currentFormat {};
    std::shared_ptr<RDRMFramebuffer> currentFb; // Currently being presented

    /* Direct scanout. The slots are accessed under device()->m_pageFlipMutex (flips may be
     * dispatched by any render thread of the device). */
    std::shared_ptr<ScanoutSlot> m_pendingScanout; // Accepted by setScanout() in the current paint
    CZSpFd m_pendingScanoutFence;
    std::shared_ptr<ScanoutSlot> m_currentSlot; // Presented by currentFb (null: a swapchain image)
    std::shared_ptr<ScanoutSlot> m_onScreenSlot; // Shown by the last completed flip
    std::vector<std::shared_ptr<ScanoutSlot>> m_limboSlots; // Of frames whose flip event was lost: released by the next flip
    std::optional<PlaneRect> m_primaryRect; // Last committed (nullopt: unknown, set on the next commit)
    bool m_swapchainStale { false }; // The screen showed scanout buffers: the swapchain images' age is reset

    const SRMConnectorInterface *iface;
    void *ifaceData;

    Swapchain swapchain {};
    UInt64 paintEventId { 0 };
    std::list<Frame> frameQueue;

    // Async communication
    std::optional<std::promise<bool>> unitPromise;
    std::promise<int> setModePromise;
    CZWeak<SRMConnectorMode> pendingMode;
};

#endif // SRMRENDERER_H
