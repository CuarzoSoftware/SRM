#include <cstring>
#include <CZ/SRM/SRMConnectorInterface.h>
#include <CZ/SRM/SRMConnectorMode.h>
#include <CZ/SRM/SRMDevice.h>
#include <CZ/SRM/SRMLog.h>
#include <CZ/SRM/SRMRenderer.h>
#include <CZ/SRM/SRMConnector.h>
#include <CZ/SRM/SRMPlane.h>
#include <CZ/SRM/SRMCrtc.h>
#include <CZ/SRM/SRMEncoder.h>
#include <CZ/SRM/SRMCore.h>
#include <CZ/SRM/SRMAtomicRequest.h>

#include <CZ/Core/Utils/CZThread.h>

#include <CZ/Ream/RImage.h>
#include <CZ/Ream/RSurface.h>
#include <CZ/Ream/RSync.h>
#include <CZ/Ream/RCore.h>
#include <CZ/Ream/RPass.h>
#include <CZ/Ream/RPainter.h>
#include <CZ/Ream/DRM/RDRMFramebuffer.h>
#include <CZ/Ream/DRM/RDumbBuffer.h>
#include <CZ/Ream/GBM/RGBMBo.h>

#include <CZ/Ream/GL/RGLMakeCurrent.h>

#include <chrono>
#include <future>
#include <drm_fourcc.h>
#include <sys/eventfd.h>
#include <poll.h>
#include <format>
#include <unistd.h>

using namespace CZ;

std::unique_ptr<SRMRenderer> SRMRenderer::Make(SRMConnector *conn, const SRMConnectorInterface *iface, void *ifaceData) noexcept
{
    if (!iface || !iface->initialized || !iface->uninitialized || !iface->presented || !iface->discarded || !iface->paint || !iface->resized)
    {
        conn->log(CZError, CZLN, "Invalid SRMConnectorInterface");
        return {};
    }

    auto rend { std::make_unique<SRMRenderer>(conn, iface, ifaceData) };

    SRMEncoder *bestEncoder;
    SRMCrtc *bestCrtc;
    SRMPlane *bestPrimaryPlane;
    SRMPlane *bestCursorPlane;

    if (!conn->findConfiguration(&bestEncoder, &bestCrtc, &bestPrimaryPlane, &bestCursorPlane))
    {
        conn->log(CZError, "Could not find a encoder, crtc or primary plane");
        return {};
    }

    rend->encoder = bestEncoder;
    rend->crtc = bestCrtc;
    rend->primaryPlane = bestPrimaryPlane;

    bestEncoder->m_currentConnector = conn;
    bestCrtc->m_currentConnector = conn;
    bestPrimaryPlane->m_currentConnector = conn;

    // When using legacy cursor IOCTLs, the plane is choosen by the driver
    if (!conn->device()->core()->m_forceLegacyCursor && conn->device()->clientCaps().Atomic)
    {
        rend->cursorPlane = bestCursorPlane;

        if (bestCursorPlane)
            bestCursorPlane->m_currentConnector = conn;
    }

    return rend;
}

SRMRenderer::SRMRenderer(SRMConnector *connector, const SRMConnectorInterface *iface, void *ifaceData) noexcept :
    conn(connector),
    iface(iface),
    ifaceData(ifaceData)
{
    log = conn->log.newWithContext("REND");
    logAtomic = log.newWithContext("ATOMIC");
    logLegacy = log.newWithContext("LEGACY");
    logScanout = log.newWithContext("SCANOUT");

    /* Wakes this renderer when a peer dispatches its flip completion (see
     * waitPendingPageFlip()). If it can't be created, poll() simply ignores
     * the negative fd and waiters fall back to their deadline re-checks. */
    m_flipEventFd.reset(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));

    if (m_flipEventFd.get() < 0)
        log(CZError, CZLN, "Failed to create the flip wake-up eventfd");
}

SRMRenderer::~SRMRenderer() noexcept
{
    {
        const std::lock_guard<std::recursive_mutex> lock { device()->m_pageFlipMutex };

        while (!frameQueue.empty())
        {
            device()->m_armedFrames.erase(&frameQueue.back());
            frameQueue.pop_back();
        }
    }

    if (encoder)
        encoder->m_currentConnector = nullptr;

    if (crtc)
        crtc->m_currentConnector = nullptr;

    if (primaryPlane)
        primaryPlane->m_currentConnector = nullptr;

    if (cursorPlane)
        cursorPlane->m_currentConnector = nullptr;
}

void SRMRenderer::initContentType() noexcept
{
    conn->setContentType(conn->contentType(), true);
}

void SRMRenderer::initGamma() noexcept
{
    conn->setGammaLUT(nullptr);
}

void SRMRenderer::initCursor() noexcept
{
    if (device()->core()->m_disableCursor)
        return;

    const bool atomic = device()->clientCaps().Atomic &&
                   !device()->core()->m_forceLegacyCursor &&
                   cursorPlane &&
                   (cursorPlane->formats().has(DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR) ||
                    cursorPlane->formats().has(DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_INVALID));

    RImageConstraints consts {};
    consts.allocator = device()->reamDevice();
    consts.writeFormats.emplace(DRM_FORMAT_ARGB8888);
    consts.caps[device()->reamDevice()] = RImageCap_GBMBo;

    if (atomic)
        consts.caps[device()->reamDevice()].add(RImageCap_DRMFb);

    for (size_t i = 0; i < 2; i++)
    {
        cursor[i].bo = RGBMBo::MakeCursor({ 64, 64 }, DRM_FORMAT_ARGB8888, device()->reamDevice());

        if (!cursor[i].bo)
            goto fail;

        if (atomic)
        {
            cursor[i].fb = RDRMFramebuffer::MakeFromGBMBo(cursor[i].bo);

            if (!cursor[i].fb)
                goto fail;
        }
    }

    cursorAPI = atomic ? CursorAPI::Atomic : CursorAPI::Legacy;
    return;

fail:
    for (size_t i = 0; i < 2; i++)
    {
        cursor[i].bo.reset();
        cursor[i].fb.reset();
    }
    cursorAPI = CursorAPI::None;
}

bool SRMRenderer::startRenderThread() noexcept
{
    std::promise<bool> initPromise;
    std::future<bool> initFuture = initPromise.get_future();

    std::thread([this](std::promise<bool> initPromise)
    {
        threadId = std::this_thread::get_id();

        if (!init())
        {
            log(CZError, CZLN, "Failed to initialize renderer");
            initPromise.set_value(false);
            return;
        }

        logInfo();

        // A busy system shouldn't make the screen drop frames
        CZThread::RequestHighPriority();
        bool firstFrame { true };

        initPromise.set_value(true);

        // Render loop
        while (true)
        {
            // Blocks until repaint or unlock is called
            waitForRepaintRequest();

            currentVSync = conn->m_vsync;

            // Uninitialize
            if (unitPromise.has_value())
            {
                unit();
                return;
            }

            // E.g. if physically unplugged
            if (isDead)
            {
                pendingRepaint = 0;
                atomicChanges = 0;
                continue;
            }

            // Set mode
            if (pendingMode)
            {
                auto modeBackup { conn->m_currentMode };
                conn->m_currentMode = pendingMode;
                pendingMode.reset();
                assert(conn->m_currentMode);

                if (applyCrtcMode())
                {
                    iface->resized(conn, ifaceData);
                    setModePromise.set_value(1); // Ok
                }
                else
                {
                    conn->m_currentMode = modeBackup;
                    if (applyCrtcMode())
                        setModePromise.set_value(0); // Rollback
                    else
                    {
                        log(CZFatal, CZLN, "Failed to apply mode and rollback to previous one (the connector was probably unplugged)");
                        isDead = true;
                        setModePromise.set_value(-1); // Dead
                        continue;
                    }
                }
            }

            // paintGL...
            if (pendingRepaint)
            {
                pendingRepaint = false;

                // The screen showed buffers presented directly: the swapchain images don't hold
                // the previous frames anymore, each one must be fully repainted (age 0). The index
                // isn't reset: the image shown before the scanout may still be on screen.
                if (m_swapchainStale)
                {
                    m_swapchainStale = false;
                    swapchain.frame = swapchain.age = 0;
                }

                rendering = true;
                rendRender();
                rendering = false;

                // The graphics driver's thread may have just been created, with the GL context
                if (firstFrame)
                {
                    firstFrame = false;
                    CZThread::RequestHighPriority();
                }

                // A buffer accepted by setScanout(): presented instead of the swapchain image,
                // which wasn't used (the swapchain doesn't advance)
                if (m_pendingScanout)
                {
                    presentScanout();
                    continue;
                }

                flipPage();
                swapchain.advanceAge();
                continue;
            }
            // Only updates the cursor, gamma, etc
            else if (atomicChanges && currentFb)
            {
                commit(currentFb, false, m_currentSlot);
            }


            /*
            if (state == SRMConnector::ChangingMode)
            {
                swapchain.resetAge();

                if (rendUpdateMode())
                {
                    conn->setState(SRMConnector::Initialized);
                    log(CZInfo, "Mode change applied");
                    continue;
                }
                else
                {
                    log(CZError, "Mode change failed");
                    conn->setState(SRMConnector::RevertingMode);
                    continue;
                }
            }
            else if (state == SRMConnector::Suspending)
            {
                conn->setState(SRMConnector::Suspended);
                rendSuspend();
                usleep(1000);
                continue;
            }
            else if (state == SRMConnector::Resuming)
            {
                conn->setState(SRMConnector::Initialized);
                swapchain.resetAge();
                rendResume();
                usleep(1000);
                continue;
            }*/

        }

    }, std::move(initPromise)).detach();

    try {
        return initFuture.get();
    }
    catch (...) {
        return false;
    }
}

bool SRMRenderer::init() noexcept
{
    initContentType();
    initGamma();
    initCursor();

    if (!applyCrtcMode())
        return false;

    iface->initialized(conn, ifaceData);
    return true;
}

void SRMRenderer::unit() noexcept
{
    iface->uninitialized(conn, ifaceData);
    conn->setCursor(nullptr);

    waitPendingPageFlip(1);

    if (device()->clientCaps().Atomic)
    {
        // Blocking if a buffer presented directly may be on screen: it's released right after
        const bool readingScanout { m_onScreenSlot || m_currentSlot || !m_limboSlots.empty() || !frameQueue.empty() };
        auto req { SRMAtomicRequest::Make(device()) };
        atomicReqAppendDisable(req);

        // Refused, the screen would keep showing its last frame (e.g. a turned off laptop panel
        // that doesn't go black): blocking (it may have been busy), then the CRTC alone
        if (req->commit(DRM_MODE_ATOMIC_ALLOW_MODESET | (readingScanout ? 0 : DRM_MODE_ATOMIC_NONBLOCK), nullptr, false) != 0)
        {
            req = SRMAtomicRequest::Make(device());
            atomicReqAppendDisable(req);

            if (const int ret { req->commit(DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr, true) }; ret != 0)
            {
                conn->log(CZError, CZLN, "Failed to turn the screen off: {}", strerror(-ret));
                req = SRMAtomicRequest::Make(device());
                req->addProperty(crtc->id(), crtc->m_propIDs.ACTIVE, 0);
                req->commit(DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr, true);
            }
        }
    }
    else
    {
        drmModeConnectorSetProperty(device()->fd(), conn->m_id, conn->m_propIDs.DPMS, DRM_MODE_DPMS_OFF);
        drmModeSetCrtc(device()->fd(), crtc->id(), 0, 0, 0, NULL, 0, NULL);
    }

    // Disabled: nothing is read anymore (also those of frames whose flip events never arrived)
    currentFb.reset();
    releaseAllSlots();

    unitPromise.value().set_value(true);
}

bool SRMRenderer::applyCrtcMode() noexcept
{
    Int32 ret;

    waitPendingPageFlip(-1);

    if (!initSwapchain())
        return false;

    if (device()->clientCaps().Atomic)
    {
        // DPMS OFF
        auto req { SRMAtomicRequest::Make(device()) };
        req->addProperty(crtc->id(), crtc->m_propIDs.ACTIVE, 0);
        req->commit(DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr, true);

        // SET MODE AND OTHER PROPS
        req = SRMAtomicRequest::Make(device());
        auto modeBlob = SRMPropertyBlob::Make(device(), &conn->currentMode()->info(), sizeof(drmModeModeInfo));
        req->attachPropertyBlob(modeBlob);
        req->addProperty(crtc->id(), crtc->m_propIDs.MODE_ID, modeBlob->id());
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.FB_ID, swapchain.fb()->id());
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.CRTC_ID, crtc->id());
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.CRTC_X, 0);
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.CRTC_Y, 0);
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.CRTC_W, conn->currentMode()->info().hdisplay);
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.CRTC_H, conn->currentMode()->info().vdisplay);
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.SRC_X, 0);
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.SRC_Y, 0);
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.SRC_W, (UInt64)conn->currentMode()->info().hdisplay << 16);
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.SRC_H, (UInt64)conn->currentMode()->info().vdisplay << 16);
        req->addProperty(conn->id(), conn->m_propIDs.CRTC_ID, crtc->id());
        if (conn->m_propIDs.link_status)
            req->addProperty(conn->id(), conn->m_propIDs.link_status, DRM_MODE_LINK_STATUS_GOOD);

        auto prevCursorIndex { cursorI };
        atomicReqAppendChanges(req, nullptr);
        ret = req->commit(DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr, true);

        // DPMS ON
        req = SRMAtomicRequest::Make(device());
        req->addProperty(crtc->id(), crtc->m_propIDs.ACTIVE, 1);
        req->commit(DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr, true);

        // The plane no longer shows a buffer presented directly (on failure its state is unknown:
        // the rects are sent again by the next commit)
        m_primaryRect.reset();
        currentFb.reset();
        releaseAllSlots();

        if (ret)
        {
            if (cursorAPI == CursorAPI::Atomic)
                cursorI = prevCursorIndex;

            logAtomic(CZError, CZLN, "Failed to set CRTC mode. DRM Error: {}", strerror(-ret));
            return false;
        }
        else
        {
            atomicChanges = 0;
            currentFb = swapchain.fb();
            m_primaryRect = fullPrimaryRect();
        }
    }
    else
    {
        drmModeConnectorSetProperty(device()->fd(), conn->m_id, conn->m_propIDs.DPMS, DRM_MODE_DPMS_OFF);

        ret = drmModeSetCrtc(device()->fd(),
                             crtc->id(),
                             swapchain.fb()->id(),
                             0,
                             0,
                             &conn->m_id,
                             1,
                             &conn->currentMode()->m_info);

        drmModeConnectorSetProperty(device()->fd(), conn->m_id, conn->m_propIDs.DPMS, DRM_MODE_DPMS_ON);

        if (ret)
        {
            logLegacy(CZError, CZLN, "Failed to set CRTC mode. DRM Error: {}", strerror(-ret));
            return false;
        }

        currentFb = swapchain.fb();
    }

    return true;
}

bool SRMRenderer::initSwapchain() noexcept
{
    swapchain = {};
    swapchain.n = device()->core()->m_buffering; // CZ_SRM_BUFFERING

    strategy = Self;
    if (initSwapchainSelf()) return true;

    strategy = Prime;
    if (initSwapchainPrime()) return true;

    strategy = Dumb;
    if (initSwapchainDumb()) return true;

    log(CZError, CZLN, "Failed to create swapchain");

    return false;
}

bool SRMRenderer::initSwapchainSelf() noexcept
{
    auto ream { RCore::Get() };

    if (ream->asRS() || device()->reamDevice() != ream->mainDevice())
        return false;

    const auto inFormats { RDRMFormatSet::Intersect(primaryPlane->formats(), device()->reamDevice()->renderFormats()) };

    if (inFormats.formats().empty())
        return false;

    std::vector<const RDRMFormat*> formats;
    formats.reserve(inFormats.formats().size() + 1);

    auto it { inFormats.formats().find(DRM_FORMAT_XRGB8888) };
    if (it != inFormats.formats().end()) formats.emplace_back(&(*it));

    it = inFormats.formats().find(DRM_FORMAT_XBGR8888);
    if (it != inFormats.formats().end()) formats.emplace_back(&(*it));

    for (const auto &fmt : inFormats.formats())
        if (fmt.format() != DRM_FORMAT_XRGB8888 && fmt.format() != DRM_FORMAT_XBGR8888)
            formats.emplace_back(&fmt);

    swapchain.images.resize(swapchain.n);
    swapchain.fbs.resize(swapchain.n);
    swapchain.surfaces.resize(swapchain.n);

    bool ok { false };

    RImageConstraints consts {};
    consts.allocator = device()->reamDevice();
    consts.caps[device()->reamDevice()] = RImageCap_Dst | RImageCap_DRMFb;

    for (const auto *fmt : formats)
    {
        ok = true;

        for (size_t i = 0; i < swapchain.n; i++)
        {
            swapchain.images[i] = RImage::Make(conn->currentMode()->size(), *fmt, &consts);

            if (!swapchain.images[i])
            {
                log(CZTrace, CZLN, "Failed to create swapchain RImage N° {}/{}", i + 1, swapchain.n);
                ok = false;
                break;
            }

            swapchain.fbs[i] = swapchain.images[i]->drmFb(device()->reamDevice());
            swapchain.surfaces[i] = RSurface::WrapImage(swapchain.images[i]);
        }

        if (ok)
            break;
    }

    return ok;
}

bool SRMRenderer::initSwapchainPrime() noexcept
{
    auto ream { RCore::Get() };

    if (ream->asRS() || device()->reamDevice() == ream->mainDevice())
        return false;

    auto textureFormats { RDRMFormatSet::Intersect(device()->reamDevice()->textureFormats(), ream->mainDevice()->renderFormats()) };
    textureFormats.removeModifier(DRM_FORMAT_MOD_INVALID);

    if (textureFormats.formats().empty())
        return false;

    // PRIME renders on the main device and samples the result on the connector's device, which
    // requires cross-device sampling (e.g. dma-buf export/import). Not all backends/GPUs support
    // it (the Ream Vulkan backend does when the buffer is dma-shareable). Probe it explicitly and,
    // if unavailable, bail so initSwapchain() falls back to the (always-available) Dumb strategy —
    // rather than allocating the PRIME scanout buffers first and only then discovering it can't work.
    {
        auto probeIt { textureFormats.formats().find(DRM_FORMAT_XRGB8888) };
        if (probeIt == textureFormats.formats().end())
            probeIt = textureFormats.formats().find(DRM_FORMAT_XBGR8888);
        if (probeIt == textureFormats.formats().end())
            probeIt = textureFormats.formats().begin();

        RImageConstraints probe {};
        probe.allocator = ream->mainDevice();
        probe.caps[ream->mainDevice()] = RImageCap_Dst;          // rendered on the main device
        probe.caps[device()->reamDevice()] = RImageCap_Src;      // sampled on the connector's device
        if (!RImage::Make(conn->currentMode()->size(), *probeIt, &probe))
        {
            log(CZTrace, CZLN, "PRIME unavailable: cross-device sampling not supported; falling back to Dumb");
            return false;
        }
    }

    const auto inFormats { RDRMFormatSet::Intersect(primaryPlane->formats(), device()->reamDevice()->renderFormats()) };

    if (inFormats.formats().empty())
        return false;

    std::vector<const RDRMFormat*> formats;
    formats.reserve(inFormats.formats().size() + 1);

    auto it { inFormats.formats().find(DRM_FORMAT_XRGB8888) };
    if (it != inFormats.formats().end()) formats.emplace_back(&(*it));

    it = inFormats.formats().find(DRM_FORMAT_XBGR8888);
    if (it != inFormats.formats().end()) formats.emplace_back(&(*it));

    for (const auto &fmt : inFormats.formats())
        if (fmt.format() != DRM_FORMAT_XRGB8888 && fmt.format() != DRM_FORMAT_XBGR8888)
            formats.emplace_back(&fmt);

    swapchain.fbs.resize(swapchain.n);
    swapchain.primeImages.resize(swapchain.n);
    swapchain.primeSurfaces.resize(swapchain.n);

    bool ok { false };

    RImageConstraints primeConsts {};
    primeConsts.allocator = device()->reamDevice();
    primeConsts.caps[device()->reamDevice()] = RImageCap_Dst | RImageCap_DRMFb;

    for (const auto *fmt : formats)
    {
        ok = true;

        for (size_t i = 0; i < swapchain.n; i++)
        {
            swapchain.primeImages[i] = RImage::Make(conn->currentMode()->size(), *fmt, &primeConsts);

            if (!swapchain.primeImages[i])
            {
                log(CZTrace, CZLN, "Failed to create swapchain RImage {}/{}", i+1, swapchain.n);
                ok = false;
                break;
            }

            swapchain.fbs[i] = swapchain.primeImages[i]->drmFb(device()->reamDevice());
            swapchain.primeSurfaces[i] = RSurface::WrapImage(swapchain.primeImages[i]);
        }

        if (ok)
            break;
    }

    if (!ok)
        return false;

    swapchain.images.resize(swapchain.n);
    swapchain.surfaces.resize(swapchain.n);

    formats.clear();
    formats.reserve(textureFormats.formats().size());

    it = textureFormats.formats().find(DRM_FORMAT_XRGB8888);
    if (it != textureFormats.formats().end()) formats.emplace_back(&(*it));

    it = textureFormats.formats().find(DRM_FORMAT_XBGR8888);
    if (it != textureFormats.formats().end()) formats.emplace_back(&(*it));

    for (const auto &fmt : textureFormats.formats())
        if (fmt.format() != DRM_FORMAT_XRGB8888 && fmt.format() != DRM_FORMAT_XBGR8888)
            formats.emplace_back(&fmt);

    ok = false;

    RImageConstraints consts {};
    consts.allocator = ream->mainDevice();
    consts.caps[ream->mainDevice()] = RImageCap_Dst;
    consts.caps[device()->reamDevice()] = RImageCap_Src;

    for (const auto *fmt : formats)
    {
        ok = true;

        for (size_t i = 0; i < swapchain.n; i++)
        {
            swapchain.images[i] = RImage::Make(conn->currentMode()->size(), *fmt, &consts);

            if (!swapchain.images[i])
            {
                log(CZTrace, CZLN, "Failed to create PRIME swapchain RImage {}/{}", i+1, swapchain.n);
                ok = false;
                break;
            }

            swapchain.surfaces[i] = RSurface::WrapImage(swapchain.images[i]);
        }

        if (ok)
            break;
    }

    return ok;
}

bool SRMRenderer::initSwapchainDumb() noexcept
{
    auto ream { RCore::Get() };

    if (!device()->reamDevice()->caps().DumbBuffer)
        return false;

    const auto inFormats { RDRMFormatSet::Intersect(primaryPlane->formats(), ream->mainDevice()->renderFormats()) };

    if (inFormats.formats().empty())
        return false;

    std::vector<const RDRMFormat*> formats;
    formats.reserve(inFormats.formats().size());
    const std::unordered_set<RFormat> preferred {
        DRM_FORMAT_XRGB8888,
        DRM_FORMAT_XBGR8888,
        DRM_FORMAT_ARGB8888,
        DRM_FORMAT_ABGR8888
    };

    auto it { inFormats.formats().find(DRM_FORMAT_XRGB8888) };
    if (it != inFormats.formats().end()) formats.emplace_back(&(*it));

    it = inFormats.formats().find(DRM_FORMAT_XBGR8888);
    if (it != inFormats.formats().end()) formats.emplace_back(&(*it));

    it = inFormats.formats().find(DRM_FORMAT_ARGB8888);
    if (it != inFormats.formats().end()) formats.emplace_back(&(*it));

    it = inFormats.formats().find(DRM_FORMAT_ABGR8888);
    if (it != inFormats.formats().end()) formats.emplace_back(&(*it));

    for (const auto &fmt : inFormats.formats())
        if (!preferred.contains(fmt.format()))
            formats.emplace_back(&fmt);

    swapchain.fbs.resize(swapchain.n);
    swapchain.dumbBuffers.resize(swapchain.n);
    swapchain.images.resize(swapchain.n);

    bool ok { false };

    RImageConstraints consts {};
    consts.allocator = ream->mainDevice();
    consts.caps[ream->mainDevice()] = RImageCap_Dst;

    for (const auto *fmt : formats)
    {
        ok = true;

        consts.readFormats.clear();
        consts.readFormats.emplace(fmt->format());

        for (size_t i = 0; i < swapchain.n; i++)
        {
            swapchain.images[i] = RImage::Make(conn->currentMode()->size(), *fmt, &consts);

            if (!swapchain.images[i])
            {
                log(CZTrace, CZLN, "Failed to create swapchain RImage {}", i);
                ok = false;
                break;
            }

            swapchain.dumbBuffers[i] = RDumbBuffer::Make(conn->currentMode()->size(), *fmt, device()->reamDevice());

            if (!swapchain.dumbBuffers[i])
            {
                for (auto format : swapchain.images[i]->readFormats())
                {
                    if (format == fmt->format())
                        continue;

                    swapchain.dumbBuffers[i] = RDumbBuffer::Make(conn->currentMode()->size(), {format, {DRM_FORMAT_MOD_LINEAR}}, device()->reamDevice());

                    if (swapchain.dumbBuffers[i])
                        break;
                }
            }

            if (!swapchain.dumbBuffers[i])
            {
                log(CZTrace, CZLN, "Failed to create RDumbBufer {}", i);
                ok = false;
                break;
            }

            swapchain.fbs[i] = swapchain.dumbBuffers[i]->fb();
        }

        if (ok)
            break;
    }

    if (!ok)
        return false;

    return ok;
}

bool SRMRenderer::flipPage() noexcept
{
    switch (strategy)
    {
    case Self:
        flipPageSelf();
        break;
    case Prime:
        flipPagePrime();
        break;
    case Dumb:
        flipPageDumb();
        break;
    }

    commit(swapchain.fb(), true);
    return true;
}

bool SRMRenderer::flipPageSelf() noexcept
{
    if (device()->core()->m_inFenceFd && device()->clientCaps().Atomic && primaryPlane->m_propIDs.IN_FENCE_FD)
    {
        if (swapchain.image()->writeSync())
        {
            swapchain.image()->writeSync()->gpuWait(device()->reamDevice());
            inFence.reset(swapchain.image()->writeSync()->fd().release());
        }
    }

    if (device()->reamDevice()->drmDriver() == RDriver::nvidia && inFence.get() < 0)
        device()->reamDevice()->wait();

    return true;
}

bool SRMRenderer::flipPagePrime() noexcept
{
    auto srcImage { swapchain.image() };
    auto ream { RCore::Get() };

    const bool gpuSync { srcImage->writeSync() && device()->caps().PrimeImport && ream->mainDevice()->caps().SyncExport };

    if (!gpuSync)
        srcImage->allocator()->wait();

    auto pass { swapchain.primeSurface()->beginPass(RPassCap_Painter, device()->reamDevice()) };
    auto *p { pass->getPainter() };
    p->setBlendMode(RBlendMode::Src);
    RDrawImageInfo info {};
    info.image = srcImage;
    info.src = SkRect::Make(srcImage->size());
    info.dst = SkIRect::MakeSize(srcImage->size());
    p->drawImage(info, &conn->damage);
    pass.reset();

    auto primeImage { swapchain.primeImage() };

    if (device()->core()->m_inFenceFd && device()->clientCaps().Atomic && primaryPlane->m_propIDs.IN_FENCE_FD)
    {
        if (primeImage->writeSync())
            inFence.reset(primeImage->writeSync()->fd().release());
    }

    return true;
}

bool SRMRenderer::flipPageDumb() noexcept
{
    auto dumb { swapchain.dumbBuffer() };
    RPixelBufferRegion info {};
    info.pixels = dumb->pixels();
    info.stride = dumb->stride();
    info.format = dumb->formatInfo().format;
    info.region = conn->damage;
    return swapchain.image()->readPixels(info);
}

void SRMRenderer::PageFlipHandler(Int32 fd, UInt32 seq, UInt32 sec, UInt32 usec, void *data) noexcept
{
    CZ_UNUSED(fd);

    if (!data)
        return;

    // Events are dispatched under the device page-flip mutex (see
    // SRMDevice::dispatchDRMEvents()). A frame whose renderer was destroyed
    // before its event arrived was disarmed on teardown, and its pointer
    // must not be dereferenced.
    SRMDevice *dev { SRMDevice::dispatchingDevice() };

    if (!dev || !dev->isFrameArmed(data))
        return;

    Frame *frame { static_cast<Frame*>(data) };
    auto *rend { frame->rend };

    dev->m_armedFrames.erase(data);
    rend->pendingPageFlip.store(false);

    /* Wakes the owner if a peer dispatched this completion. Written under the
     * same mutex that cleared the flag, so the wake-up can't be lost. */
    if (rend->m_flipEventFd.get() >= 0)
    {
        const UInt64 one { 1 };
        const ssize_t written { write(rend->m_flipEventFd.get(), &one, sizeof(one)) };
        CZ_UNUSED(written);
    }

    // The buffer now on screen (null: a swapchain image). Copied: the frame is erased below.
    const auto shownSlot { frame->scanout };

    for (auto it = rend->frameQueue.begin(); it != rend->frameQueue.end();)
    {
        if ((*it).info.paintEventId != frame->info.paintEventId)
        {
            if ((*it).info.flags != 0)
                rend->iface->discarded(rend->conn, (*it).info.paintEventId, frame->rend->ifaceData);

            // Superseded before its own event: not on screen anymore
            if ((*it).scanout && (*it).scanout != shownSlot)
            {
                rend->logScanout(CZTrace, "{} superseded before its flip event", SlotString(*(*it).scanout));
                rend->releaseSlot((*it).scanout);
            }

            it = rend->eraseFrame(it);
        }
        else
        {
            if (frame->info.flags.get() != 0)
            {
                frame->info.seq = seq;

                if (frame->info.flags.has(CZPresentationTime::VSync))
                {
                    frame->info.time.tv_sec = sec;
                    frame->info.time.tv_nsec = usec * 1000;
                    frame->info.period = rend->conn->currentMode()->info().vrefresh == 0 ? 0 : 1000000000/rend->conn->currentMode()->info().vrefresh;
                }
                else
                {
                    frame->info.period = 0;
                    clock_gettime(rend->device()->caps().TimestampMonotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, &frame->info.time);
                }

                rend->iface->presented(rend->conn, (*it).info, frame->rend->ifaceData);
            }

            it = rend->eraseFrame(it);
            break;
        }
    }

    if (shownSlot && shownSlot != rend->m_onScreenSlot)
        rend->logScanout(CZTrace, "Presented {} (seq {})", SlotString(*shownSlot), seq);

    rend->slotPresented(shownSlot);
}

void SRMRenderer::waitForRepaintRequest() noexcept
{
    const bool needsWait { (!pendingRepaint && atomicChanges == 0) || device()->core()->isSuspended() };

    if (needsWait)
    {
        atomicChanges.set(0);
        repaintSemaphore.acquire();
        repaintWakePending.store(false);
    }
}

std::list<SRMRenderer::Frame>::iterator SRMRenderer::eraseFrame(std::list<Frame>::iterator it) noexcept
{
    const std::lock_guard<std::recursive_mutex> lock { device()->m_pageFlipMutex };
    device()->m_armedFrames.erase(&*it);
    return frameQueue.erase(it);
}

bool SRMRenderer::waitPendingPageFlip(int iterLimit) noexcept
{
    // Flip completions are dispatched, under the device page-flip mutex, by
    // whichever render thread is waiting: the fd is O_NONBLOCK so concurrent
    // drains are harmless no-op reads, never blocking ones. A completion
    // consumed on behalf of a peer wakes it through m_flipEventFd, written
    // by PageFlipHandler under the same mutex that clears pendingPageFlip,
    // so wake-ups can't be lost. No dedicated thread is required for a
    // waiter to never get stuck.
    if (iterLimit == 0)
        return !pendingPageFlip.load();

    if (!pendingPageFlip.load())
        return true;

    // A flip whose completion event is lost must not wedge the connector
    // forever. Bounded callers keep their millisecond-scale budget;
    // unbounded callers recover after 3s by discarding the frames queued
    // for the lost event (any late arrival is dropped, disarmed).
    const auto timeout { iterLimit < 0 ? std::chrono::milliseconds(3000) : std::chrono::milliseconds(iterLimit) };
    const auto deadline { std::chrono::steady_clock::now() + timeout };

    pollfd fds[2] {};
    fds[0].fd = device()->fd();
    fds[0].events = POLLIN;
    fds[1].fd = m_flipEventFd.get(); // Negative fds are ignored by poll()
    fds[1].events = POLLIN;

    while (pendingPageFlip.load())
    {
        const auto now { std::chrono::steady_clock::now() };

        if (now >= deadline)
        {
            const std::lock_guard<std::recursive_mutex> lock { device()->m_pageFlipMutex };

            if (!pendingPageFlip.load())
                break;

            log(CZWarning, CZLN, "Page flip event not delivered: recovering connector.");

            while (!frameQueue.empty())
            {
                auto &frame { frameQueue.back() };

                if (frame.info.flags.get() != 0)
                    iface->discarded(conn, frame.info.paintEventId, ifaceData);

                // Its buffer may be on screen or not: released by the next completed flip
                if (frame.scanout && frame.scanout != m_onScreenSlot)
                {
                    logScanout(CZDebug, "{}: flip event lost, released by the next flip", SlotString(*frame.scanout));
                    m_limboSlots.emplace_back(frame.scanout);
                }

                device()->m_armedFrames.erase(&frame);
                frameQueue.pop_back();
            }

            pendingPageFlip.store(false);
            return false;
        }

        const auto remainingMs { std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count() + 1 };
        fds[0].revents = fds[1].revents = 0;
        poll(fds, 2, static_cast<int>(remainingMs));

        // A peer dispatched our completion: drain the wake-up counter
        if (fds[1].revents & POLLIN)
        {
            UInt64 count;
            const ssize_t bytesRead { read(m_flipEventFd.get(), &count, sizeof(count)) };
            CZ_UNUSED(bytesRead);
        }

        if (fds[0].revents & POLLIN)
            device()->dispatchDRMEvents();
    }

    return true;
}

void SRMRenderer::commit(std::shared_ptr<RDRMFramebuffer> fb, bool notify, std::shared_ptr<ScanoutSlot> scanout) noexcept
{
    assert(fb);

    int ret { 0 };

    if (pendingPageFlip || swapchain.n == 1 || swapchain.n > 2)
        waitPendingPageFlip(-1);

    // Presented directly: reported as zero-copy
    const CZBitset<CZPresentationTime::Flags> zeroCopy { scanout ? CZPresentationTime::ZeroCopy : CZPresentationTime::Flags(0) };

    if (device()->clientCaps().Atomic)
    {
        const std::lock_guard<std::recursive_mutex> lock { propsMutex };

        // The primary plane's rects are only sent when they change (async flips only accept FB_ID changes)
        const PlaneRect rect { scanout ? PlaneRect { scanout->src, scanout->dst } : fullPrimaryRect() };
        const bool rectChanged { !m_primaryRect || *m_primaryRect != rect };
        const PlaneRect *rectProps { rectChanged ? &rect : nullptr };

        const bool asyncFlip { !currentVSync && atomicChanges.get() == 0 && !rectChanged && !primaryPlane->m_syncOnlyModifiers.contains(fb->modifier()) };

        // DRM_MODE_PAGE_FLIP_ASYNC only accepts changing the fb of the primary plane
        if (asyncFlip)
        {
            auto req { SRMAtomicRequest::Make(device()) };
            atomicReqAppendPrimaryPlane(req, fb);

            // Arming (frame registration + pendingPageFlip) and the commit
            // ioctl are serialized with flip dispatch under the device mutex,
            // so a completion can only clear the flag of a flip that was
            // actually committed: the flag can never be left stuck armed.
            const std::lock_guard<std::recursive_mutex> lock { device()->m_pageFlipMutex };
            auto frame { enqueueCurrentFrame(notify ? CZPresentationTime::HWClock | CZPresentationTime::HWCompletion | zeroCopy : 0, scanout) };
            pendingPageFlip.store(true);
            ret = req->commit(DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_PAGE_FLIP_ASYNC | DRM_MODE_ATOMIC_NONBLOCK, &(*frame), false);

            if (ret)
            {
                pendingPageFlip.store(false);
                device()->m_armedFrames.erase(&*frame);
                frameQueue.erase(frame);

                // Even if async flips are supported some drivers may not handle specific modifiers and report EINVAL
                if (ret == -EINVAL && fb->modifier() != DRM_FORMAT_MOD_INVALID)
                {
                    logAtomic(CZTrace, "Async pageflip failed: {}. Modifier {} added to sync-only list.", strerror(-ret), RDRMFormat::ModifierName(fb->modifier()));
                    primaryPlane->m_syncOnlyModifiers.emplace(fb->modifier());
                }
            }
        }

        // Sync flip
        if (!asyncFlip || ret)
        {
            auto req { SRMAtomicRequest::Make(device()) };
            atomicReqAppendChanges(req, fb, rectProps);
            const auto prevCursorIndex { cursorI };

            const std::lock_guard<std::recursive_mutex> lock { device()->m_pageFlipMutex };
            auto frame { enqueueCurrentFrame(notify ? CZPresentationTime::HWClock | CZPresentationTime::HWCompletion | CZPresentationTime::VSync | zeroCopy : 0, scanout) };
            pendingPageFlip.store(true);
            ret = req->commit(DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK, &(*frame), false);

            if (ret)
            {
                pendingPageFlip.store(false);
                device()->m_armedFrames.erase(&*frame);
                frameQueue.erase(frame);

                if (cursorPlane)
                    cursorI = prevCursorIndex;

                logAtomic(CZTrace, CZLN, "Failed to page flip. DRM Error: {}", strerror(-ret));
            }
            else
            {
                atomicChanges = 0;

                if (rectChanged)
                    m_primaryRect = rect;
            }
        }
    }
    else
    {
        const auto primaryPlaneFb { fb->id() };
        const bool asyncFlip { !currentVSync && !primaryPlane->m_syncOnlyModifiers.contains(fb->modifier()) };

        if (asyncFlip)
        {
            const std::lock_guard<std::recursive_mutex> lock { device()->m_pageFlipMutex };
            auto frame { enqueueCurrentFrame(notify ? CZPresentationTime::HWClock | CZPresentationTime::HWCompletion | zeroCopy : 0, scanout) };
            pendingPageFlip.store(true);
            ret = drmModePageFlip(device()->fd(), crtc->id(), primaryPlaneFb, DRM_MODE_PAGE_FLIP_ASYNC | DRM_MODE_PAGE_FLIP_EVENT, &(*frame));

            if (ret)
            {
                pendingPageFlip.store(false);
                device()->m_armedFrames.erase(&*frame);
                frameQueue.erase(frame);

                // Even if async flips are supported some drivers may not handle specific modifiers and report EINVAL
                if (ret == -EINVAL && fb->modifier() != DRM_FORMAT_MOD_INVALID)
                {
                    logLegacy(CZTrace, "Async pageflip failed: {}. Modifier {} added to sync-only list.", strerror(-ret), RDRMFormat::ModifierName(fb->modifier()));
                    primaryPlane->m_syncOnlyModifiers.emplace(fb->modifier());
                }
            }
        }

        if (!asyncFlip || ret)
        {
            const std::lock_guard<std::recursive_mutex> lock { device()->m_pageFlipMutex };
            auto frame { enqueueCurrentFrame(notify ? CZPresentationTime::HWClock | CZPresentationTime::HWCompletion | CZPresentationTime::VSync | zeroCopy : 0, scanout) };
            pendingPageFlip.store(true);
            ret = drmModePageFlip(device()->fd(), crtc->id(), primaryPlaneFb, DRM_MODE_PAGE_FLIP_EVENT, &(*frame));

            if (ret)
            {
                pendingPageFlip.store(false);
                device()->m_armedFrames.erase(&*frame);
                frameQueue.erase(frame);

                logLegacy(CZTrace, CZLN, "Failed to page flip. DRM Error: {}", strerror(-ret));
            }
        }
    }

    // The kernel doesn't own the in-fence: closed once every attempt is done (an async flip
    // falling back to a sync one needs it too)
    inFence.reset(-1);

    if (ret)
    {
        if (notify)
            iface->discarded(conn, paintEventId, ifaceData);

        // A new buffer presented directly that never reached the screen
        if (scanout && scanout != m_currentSlot)
        {
            // Busy (a previous commit still in progress) says nothing about the buffer: not reported
            // as failed (callers blacklist those), only discarded and released
            const bool transient { ret == -EBUSY || ret == -EAGAIN || ret == -EINTR };
            logScanout(transient ? CZDebug : CZWarning, "Commit of {} failed: {} (frame discarded{})",
                       SlotString(*scanout), strerror(-ret), transient ? ", transient" : "");

            if (!transient && iface->scanoutFailed)
                iface->scanoutFailed(conn, scanout->id, ret, ifaceData);

            const std::lock_guard<std::recursive_mutex> lock { device()->m_pageFlipMutex };
            releaseSlot(scanout);
        }
    }
    else
    {
        if (scanout && scanout != m_currentSlot)
            logScanout(CZTrace, "Committed {} (paint event {})", SlotString(*scanout), paintEventId);

        currentFb = fb;
        m_currentSlot = scanout;

        if (scanout)
            m_swapchainStale = true;
    }

    if (swapchain.n == 2 || firstPageFlip)
    {
        firstPageFlip = false;
        waitPendingPageFlip(-1);
    }
}

std::list<SRMRenderer::Frame>::iterator SRMRenderer::enqueueCurrentFrame(CZBitset<CZPresentationTime::Flags> flags, std::shared_ptr<ScanoutSlot> scanout) noexcept
{
    const std::lock_guard<std::recursive_mutex> lock { device()->m_pageFlipMutex };
    frameQueue.emplace_back(Frame{.rend = this, .info = {}, .scanout = std::move(scanout)});
    frameQueue.back().info.flags = flags;
    frameQueue.back().info.paintEventId = paintEventId;
    device()->m_armedFrames.insert(&frameQueue.back());
    return std::prev(frameQueue.end());
}

/* Direct scanout */

SRMRenderer::PlaneRect SRMRenderer::fullPrimaryRect() const noexcept
{
    const auto &mode { conn->currentMode()->info() };
    return PlaneRect {
        .src = SkRect::MakeWH(mode.hdisplay, mode.vdisplay),
        .dst = SkIRect::MakeWH(mode.hdisplay, mode.vdisplay) };
}

SRMRenderer::PlaneRect SRMRenderer::scanoutRect(const SRMScanout &scanout) const noexcept
{
    const auto &mode { conn->currentMode()->info() };
    return PlaneRect {
        .src = scanout.src.isEmpty() ? SkRect::Make(scanout.fb->size()) : scanout.src,
        .dst = scanout.dst.isEmpty() ? SkIRect::MakeWH(mode.hdisplay, mode.vdisplay) : scanout.dst };
}

SRMScanoutResult SRMRenderer::checkScanout(const SRMScanout &scanout) const noexcept
{
    if (device()->core()->m_disableScanout)
        return SRMScanoutResult::Disabled;

    if (!device()->clientCaps().Atomic)
        return SRMScanoutResult::LegacyAPI;

    if (!scanout.fb)
        return SRMScanoutResult::NoFramebuffer;

    if (scanout.fb->device() != device()->reamDevice())
        return SRMScanoutResult::WrongDevice;

    const auto &formats { primaryPlane->formats() };

    if (scanout.fb->hasModifier())
    {
        if (!formats.has(scanout.fb->format(), scanout.fb->modifier()))
            return SRMScanoutResult::FormatUnsupported;
    }
    // Implicit modifier: the driver picks the layout, only the format can be checked
    else if (formats.formats().find(scanout.fb->format()) == formats.formats().end())
        return SRMScanoutResult::FormatUnsupported;

    const auto *mode { conn->currentMode() };

    if (!mode)
        return SRMScanoutResult::Uninitialized;

    if (scanout.src.isEmpty() && scanout.dst.isEmpty()
        && (scanout.fb->size().width() != mode->info().hdisplay || scanout.fb->size().height() != mode->info().vdisplay))
        return SRMScanoutResult::SizeMismatch;

    return SRMScanoutResult::Ok;
}

SRMScanoutResult SRMRenderer::setScanout(SRMScanout &&scanout) noexcept
{
    if (std::this_thread::get_id() != threadId || !rendering)
    {
        logScanout(CZDebug, CZLN, "Refused: setScanout() called outside the paint callback");
        return SRMScanoutResult::NotInPaint;
    }

    const auto check { checkScanout(scanout) };

    if (check != SRMScanoutResult::Ok)
    {
        if (scanout.fb)
            logScanout(CZDebug, "Refused #{} {}x{} {} {}: {}", scanout.id, scanout.fb->size().width(), scanout.fb->size().height(),
                       RDRMFormat::FormatName(scanout.fb->format()), RDRMFormat::ModifierName(scanout.fb->modifier()),
                       SRMScanoutResultString(check));
        else
            logScanout(CZDebug, "Refused #{}: {}", scanout.id, SRMScanoutResultString(check));
        return check;
    }

    // Without IN_FENCE_FD the kernel can't wait for the buffer to be ready: only if it already is
    if (scanout.inFence.get() >= 0 && !(device()->core()->m_inFenceFd && primaryPlane->m_propIDs.IN_FENCE_FD))
    {
        pollfd pfd { .fd = scanout.inFence.get(), .events = POLLIN, .revents = 0 };

        if (poll(&pfd, 1, 0) != 1)
        {
            logScanout(CZDebug, "Refused #{}: FenceNotSignaled (no IN_FENCE_FD to wait for it)", scanout.id);
            return SRMScanoutResult::FenceNotSignaled;
        }
    }

    // Test the commit presentScanout() would do, with the other pending changes (cursor, gamma...)
    const PlaneRect rect { scanoutRect(scanout) };

    {
        const std::lock_guard<std::recursive_mutex> lock { propsMutex };
        const bool rectChanged { !m_primaryRect || *m_primaryRect != rect };
        auto req { SRMAtomicRequest::Make(device()) };
        const auto prevCursorIndex { cursorI };
        atomicReqAppendChanges(req, nullptr);
        cursorI = prevCursorIndex; // Only advanced by real commits
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.FB_ID, scanout.fb->id());

        if (rectChanged)
        {
            const auto fixed = [](SkScalar v) -> UInt64 { return static_cast<UInt64>(v * 65536.f + 0.5f); };
            req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.SRC_X, fixed(rect.src.x()));
            req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.SRC_Y, fixed(rect.src.y()));
            req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.SRC_W, fixed(rect.src.width()));
            req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.SRC_H, fixed(rect.src.height()));
            req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.CRTC_X, static_cast<UInt64>(rect.dst.x()));
            req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.CRTC_Y, static_cast<UInt64>(rect.dst.y()));
            req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.CRTC_W, static_cast<UInt64>(rect.dst.width()));
            req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.CRTC_H, static_cast<UInt64>(rect.dst.height()));
        }

        const int ret { req->commit(DRM_MODE_ATOMIC_TEST_ONLY, nullptr, false) };

        if (ret)
        {
            logScanout(CZDebug, "Refused #{} {}x{} {} {}: TestFailed ({}){}", scanout.id,
                       scanout.fb->size().width(), scanout.fb->size().height(),
                       RDRMFormat::FormatName(scanout.fb->format()), RDRMFormat::ModifierName(scanout.fb->modifier()),
                       strerror(-ret), rectChanged ? ", with SRC/CRTC rects" : "");
            return SRMScanoutResult::TestFailed;
        }
    }

    // Replaces a buffer accepted earlier in this paint: it won't be presented
    if (m_pendingScanout)
    {
        const std::lock_guard<std::recursive_mutex> lock { device()->m_pageFlipMutex };
        releaseSlot(m_pendingScanout);
    }

    m_pendingScanout = std::make_shared<ScanoutSlot>(ScanoutSlot {
        .fb = std::move(scanout.fb),
        .src = rect.src,
        .dst = rect.dst,
        .id = scanout.id });
    m_pendingScanoutFence = std::move(scanout.inFence);
    logScanout(CZTrace, "Accepted {}{}", SlotString(*m_pendingScanout), m_pendingScanoutFence.get() >= 0 ? " (with in-fence)" : "");
    return SRMScanoutResult::Ok;
}

void SRMRenderer::presentScanout() noexcept
{
    auto slot { std::move(m_pendingScanout) };
    m_pendingScanout.reset();

    // The kernel waits for it before reading the buffer. Without IN_FENCE_FD (or if disabled), the
    // buffer's implicit fences are the only sync.
    if (device()->core()->m_inFenceFd && primaryPlane->m_propIDs.IN_FENCE_FD)
        inFence = std::move(m_pendingScanoutFence);
    else
        m_pendingScanoutFence.reset(-1);

    commit(slot->fb, true, slot);
}

void SRMRenderer::releaseSlot(const std::shared_ptr<ScanoutSlot> &slot) noexcept
{
    if (!slot || slot->released)
        return;

    slot->released = true;
    logScanout(CZTrace, "Released {}", SlotString(*slot));

    if (iface->scanoutReleased)
        iface->scanoutReleased(conn, slot->id, ifaceData);
}

std::string SRMRenderer::SlotString(const ScanoutSlot &slot) noexcept
{
    if (!slot.fb)
        return std::format("#{}", slot.id);

    return std::format("#{} {}x{} {} {}", slot.id, slot.fb->size().width(), slot.fb->size().height(),
                       RDRMFormat::FormatName(slot.fb->format()), RDRMFormat::ModifierName(slot.fb->modifier()));
}

void SRMRenderer::slotPresented(const std::shared_ptr<ScanoutSlot> &slot) noexcept
{
    if (slot != m_onScreenSlot)
    {
        if (slot && !m_onScreenSlot)
            logScanout(CZDebug, "Presenting client buffers directly ({})", SlotString(*slot));
        else if (!slot && m_onScreenSlot)
            logScanout(CZDebug, "Back to composited frames");

        releaseSlot(m_onScreenSlot);
        m_onScreenSlot = slot;
    }

    // Frames whose flip events were lost: superseded by this one
    for (auto &limbo : m_limboSlots)
        if (limbo != slot)
            releaseSlot(limbo);

    m_limboSlots.clear();
}

void SRMRenderer::releaseAllSlots() noexcept
{
    const std::lock_guard<std::recursive_mutex> lock { device()->m_pageFlipMutex };

    if (m_onScreenSlot || m_currentSlot || m_pendingScanout || !m_limboSlots.empty())
        logScanout(CZDebug, "Releasing every buffer presented directly (modeset or uninitialized)");

    for (auto &frame : frameQueue)
        releaseSlot(frame.scanout);

    for (auto &limbo : m_limboSlots)
        releaseSlot(limbo);

    releaseSlot(m_onScreenSlot);
    releaseSlot(m_currentSlot);
    releaseSlot(m_pendingScanout);
    m_limboSlots.clear();
    m_onScreenSlot.reset();
    m_currentSlot.reset();
    m_pendingScanout.reset();
    m_pendingScanoutFence.reset(-1);
}

bool SRMRenderer::rendRender() noexcept
{
    const auto currentImageRect { SkIRect::MakeSize(swapchain.image()->size()) };
    conn->damage.setRect(currentImageRect);
    paintEventId++;
    iface->paint(conn, ifaceData);
    conn->damage.op(currentImageRect, SkRegion::kIntersect_Op);
    return false;
}

bool SRMRenderer::rendUpdateMode() noexcept
{
    return false;
}

bool SRMRenderer::rendSuspend() noexcept
{
    return false;
}

bool SRMRenderer::rendResume() noexcept
{
    return false;
}

void SRMRenderer::atomicReqAppendChanges(std::shared_ptr<SRMAtomicRequest> req, std::shared_ptr<RDRMFramebuffer> fb, const PlaneRect *rect) noexcept
{
    if (fb)
        atomicReqAppendPrimaryPlane(req, fb, rect);

    if (atomicChanges.has(CHContentType))
        req->addProperty(conn->id(), conn->m_propIDs.content_type, static_cast<UInt64>(conn->contentType()));

    if (atomicChanges.has(CHGammaLUT))
        req->addProperty(crtc->id(), crtc->m_propIDs.GAMMA_LUT, gammaBlob ? gammaBlob->id() : 0);

    if (cursorAPI == CursorAPI::Atomic)
    {
        bool updatedFB { false };

        if (atomicChanges.has(CHCursorBuffer))
        {
            cursorI = 1 - cursorI;

            if (cursorVisible)
            {
                req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.FB_ID, cursor[cursorI].fb->id());
                updatedFB = 1;
            }
        }

        UInt8 updatedVisibility = 0;

        if (atomicChanges.has(CHCursorVisibility))
        {
            if (cursorVisible)
            {
                updatedVisibility = 1;

                if (!updatedFB)
                    req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.FB_ID, cursor[cursorI].fb->id());

                req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.CRTC_ID, crtc->id());
                req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.CRTC_X, cursorPos.x());
                req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.CRTC_Y, cursorPos.y());
                req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.CRTC_W, 64);
                req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.CRTC_H, 64);
                req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.SRC_X, 0);
                req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.SRC_Y, 0);
                req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.SRC_W, (UInt64)64 << 16);
                req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.SRC_H, (UInt64)64 << 16);
            }
            else
            {
                req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.CRTC_ID, 0);
                req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.FB_ID, 0);
            }
        }

        if (atomicChanges.has(CHCursorPosition))
        {
            if (!updatedVisibility)
            {
                req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.CRTC_X, cursorPos.x());
                req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.CRTC_Y, cursorPos.y());
            }
        }
    } 
}

void SRMRenderer::atomicReqAppendPrimaryPlane(std::shared_ptr<SRMAtomicRequest> req, std::shared_ptr<RDRMFramebuffer> fb, const PlaneRect *rect) noexcept
{
    // Note: Both fb and crtc must be set or neither
    req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.FB_ID, fb ? fb->id() : 0);

    // The kernel only uses the fd to access the dma fence, it doesn't own it: inFence is closed by
    // commit() once every attempt is done (an async flip may fall back to a sync one)
    if (primaryPlane->m_propIDs.IN_FENCE_FD)
       req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.IN_FENCE_FD, inFence.get());

    if (rect)
    {
        // SRC_* in 16.16 fixed point
        const auto fixed = [](SkScalar v) -> UInt64 { return static_cast<UInt64>(v * 65536.f + 0.5f); };
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.SRC_X, fixed(rect->src.x()));
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.SRC_Y, fixed(rect->src.y()));
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.SRC_W, fixed(rect->src.width()));
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.SRC_H, fixed(rect->src.height()));
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.CRTC_X, static_cast<UInt64>(rect->dst.x()));
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.CRTC_Y, static_cast<UInt64>(rect->dst.y()));
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.CRTC_W, static_cast<UInt64>(rect->dst.width()));
        req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.CRTC_H, static_cast<UInt64>(rect->dst.height()));
    }
}

void SRMRenderer::atomicReqAppendDisable(std::shared_ptr<SRMAtomicRequest> req) noexcept
{
    req->addProperty(crtc->id(), crtc->m_propIDs.ACTIVE, 0);
    req->addProperty(crtc->id(), crtc->m_propIDs.MODE_ID, 0);
    req->addProperty(conn->id(), conn->m_propIDs.CRTC_ID, 0);
    req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.CRTC_ID, 0);
    req->addProperty(primaryPlane->id(), primaryPlane->m_propIDs.FB_ID, 0);

    // The cursor's too: hiding it is only applied with the next frame, and a plane still on a CRTC
    // that's turned off makes the kernel refuse the whole request
    if (cursorPlane && cursorAPI == CursorAPI::Atomic)
    {
        req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.CRTC_ID, 0);
        req->addProperty(cursorPlane->id(), cursorPlane->m_propIDs.FB_ID, 0);
    }
}

void SRMRenderer::logInfo() noexcept
{
    if (SRMLog.level() >= CZInfo)
    {
        auto ream { RCore::Get() };
        printf("\n");
        SRMLog(CZInfo, "---------------- Connector Initialized ----------------");
        SRMLog(CZInfo, "Name: {} {} {}", conn->name(), conn->model(), conn->make());
        SRMLog(CZInfo, "Mode: {} x {} @ {}", conn->currentMode()->size().width(), conn->currentMode()->size().height(), conn->currentMode()->refreshRate());
        SRMLog(CZInfo, "Strategy: {}", StrategyString(strategy));
        SRMLog(CZInfo, "DRM API: {}", device()->clientCaps().Atomic ? "Atomic" : "Legacy");
        SRMLog(CZInfo, "Device: {} - {}", device()->nodeName(), device()->reamDevice()->drmDriverName());
        SRMLog(CZInfo, "Renderer: {} - {}", ream->mainDevice()->srmDevice()->nodeName(), ream->mainDevice()->drmDriverName());
        SRMLog(CZInfo, "Surface Format: {} - {}", RDRMFormat::FormatName(swapchain.images[0]->formatInfo().format), RDRMFormat::ModifierName(swapchain.images[0]->modifier()));
        SRMLog(CZInfo, "Buffering: {}", swapchain.n);
        SRMLog(CZInfo, "Cursor Plane: {}", cursor[0].bo != nullptr);
        SRMLog(CZInfo, "-------------------------------------------------------\n");
    }
}

SRMDevice *SRMRenderer::device() const noexcept
{
    return conn->device();
}
