#include <CZ/SRM/SRMAtomicRequest.h>
#include <CZ/SRM/SRMDevice.h>
#include <unistd.h>

using namespace CZ;

std::shared_ptr<SRMAtomicRequest> SRMAtomicRequest::Make(SRMDevice *device) noexcept
{
    if (!device || !device->clientCaps().Atomic)
    {
        SRMLog(CZDebug, CZLN, "Invalid device");
        return {};
    }

    drmModeAtomicReqPtr req { drmModeAtomicAlloc() };
    if (!req) return {};

    return std::shared_ptr<SRMAtomicRequest>(new SRMAtomicRequest(device, req));
}

int SRMAtomicRequest::commit(UInt32 flags, SRMRenderer::Frame *frame, bool forceRetry) noexcept
{
    if (!forceRetry)
        return drmModeAtomicCommit(device()->fd(), m_req, flags, frame);

    int ret;

    // EVENT + TEST is not allowed
    const UInt32 testFlags { (flags & ~DRM_MODE_PAGE_FLIP_EVENT) | DRM_MODE_ATOMIC_TEST_ONLY };
retry:
    ret = drmModeAtomicCommit(device()->fd(), m_req, testFlags, frame);

    if (ret == -16) // -EBUSY
    {
        usleep(2000);
        goto retry;
    }

    return drmModeAtomicCommit(device()->fd(), m_req, flags, frame);
}

void SRMAtomicRequest::attachPropertyBlob(std::shared_ptr<SRMPropertyBlob> blob) noexcept
{
    m_blobs.emplace_back(blob);
}

void SRMAtomicRequest::attachFd(int fd) noexcept
{
    if (fd >= 0)
        m_fds.emplace(fd);
}

int SRMAtomicRequest::addProperty(UInt32 objectId, UInt32 propertyId, UInt64 value) noexcept
{
    return drmModeAtomicAddProperty(m_req, objectId, propertyId, value);
}

SRMAtomicRequest::~SRMAtomicRequest() noexcept
{
    for (auto fd : m_fds)
        close(fd);

    drmModeAtomicFree(m_req);
}
