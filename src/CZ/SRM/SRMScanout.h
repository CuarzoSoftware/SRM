#ifndef CZ_SRMSCANOUT_H
#define CZ_SRMSCANOUT_H

#include <CZ/SRM/SRM.h>
#include <CZ/Ream/Ream.h>
#include <CZ/Core/CZSpFd.h>
#include <CZ/skia/core/SkRect.h>
#include <memory>
#include <string_view>

namespace CZ
{
    /**
     * @brief A buffer presented directly on a connector's primary plane (direct scanout).
     *
     * See SRMConnector::setScanout().
     */
    struct SRMScanout
    {
        /// The framebuffer to present. It must belong to the connector's device (SRMDevice::reamDevice()).
        std::shared_ptr<RDRMFramebuffer> fb;

        /// The part of the buffer to present, in buffer pixels. Empty: the whole buffer.
        SkRect src {};

        /// Where to present it, in mode pixels. Empty: the whole mode.
        SkIRect dst {};

        /**
         * @brief Sync file signaled when the buffer is ready to be read (e.g. the client's acquire fence).
         *
         * The kernel waits for it before scanning the buffer out (primary plane IN_FENCE_FD). Optional:
         * buffers with implicit synchronization don't need one.
         */
        CZSpFd inFence;

        /// The caller's identifier, passed back to SRMConnectorInterface::scanoutReleased() and scanoutFailed().
        UInt64 id {};
    };

    /// @brief Result of SRMConnector::setScanout() and checkScanout().
    enum class SRMScanoutResult
    {
        Ok,                 ///< The buffer can be (or will be) presented
        Disabled,           ///< Disabled with CZ_SRM_DISABLE_DIRECT_SCANOUT=1
        Uninitialized,      ///< The connector isn't initialized
        NotInPaint,         ///< setScanout() was called outside the paint callback
        LegacyAPI,          ///< The device doesn't use the atomic API (no test commits)
        NoFramebuffer,      ///< SRMScanout::fb is null
        WrongDevice,        ///< The framebuffer belongs to another device
        FormatUnsupported,  ///< The primary plane doesn't support the buffer's format/modifier
        SizeMismatch,       ///< No src/dst rects given and the buffer size differs from the mode's
        FenceNotSignaled,   ///< The in-fence isn't signaled yet and the plane can't wait for it (no IN_FENCE_FD)
        TestFailed          ///< The kernel rejected the configuration (atomic test commit)
    };

    /// @brief Name of an SRMScanoutResult, for logs.
    inline std::string_view SRMScanoutResultString(SRMScanoutResult result) noexcept
    {
        switch (result)
        {
        case SRMScanoutResult::Ok:                return "Ok";
        case SRMScanoutResult::Disabled:          return "Disabled";
        case SRMScanoutResult::Uninitialized:     return "Uninitialized";
        case SRMScanoutResult::NotInPaint:        return "NotInPaint";
        case SRMScanoutResult::LegacyAPI:         return "LegacyAPI";
        case SRMScanoutResult::NoFramebuffer:     return "NoFramebuffer";
        case SRMScanoutResult::WrongDevice:       return "WrongDevice";
        case SRMScanoutResult::FormatUnsupported: return "FormatUnsupported";
        case SRMScanoutResult::SizeMismatch:      return "SizeMismatch";
        case SRMScanoutResult::FenceNotSignaled:  return "FenceNotSignaled";
        case SRMScanoutResult::TestFailed:        return "TestFailed";
        }
        return "Unknown";
    }
}

#endif // CZ_SRMSCANOUT_H
