#include <aquamarine/backend/drm/Atomic.hpp>
#include <aquamarine/backend/Session.hpp>
#include <cstring>
#include "shared.hpp"

using namespace Aquamarine;
using namespace Hyprutils::Memory;

static drmModeModeInfo mode      = {.clock = 420000};
static bool            readable  = true;
static unsigned        modeReads = 0, bpcReads = 0;

static std::vector<pixman_box32_t> damageRects;

// Keep libdrm's property and blob handling, replacing only the device boundary.
extern "C" int libseat_open_device(libseat*, const char*, int*) {
    return -1;
}

extern "C" int drmIoctl(int, unsigned long request, void* arg) {
    if (request == DRM_IOCTL_MODE_OBJ_GETPROPERTIES) {
        auto&      props = *static_cast<drm_mode_obj_get_properties*>(arg);
        const bool crtc  = props.obj_id == 4;
        if (crtc)
            ++modeReads;
        else
            ++bpcReads;
        if (props.count_props) {
            *reinterpret_cast<uint32_t*>(props.props_ptr)       = crtc ? 8 : 12;
            *reinterpret_cast<uint64_t*>(props.prop_values_ptr) = crtc ? 11 : 12;
        }
        props.count_props = 1;
        return 0;
    }
    if (request == DRM_IOCTL_MODE_CREATEPROPBLOB) {
        auto&       blob  = *static_cast<drm_mode_create_blob*>(arg);
        const auto* rects = reinterpret_cast<const pixman_box32_t*>(blob.data);
        damageRects.assign(rects, rects + blob.length / sizeof(*rects));
        blob.blob_id = 13;
        return 0;
    }
    if (request == DRM_IOCTL_MODE_GETPROPBLOB) {
        ++modeReads;
        auto& blob = *static_cast<drm_mode_get_blob*>(arg);
        if (!readable || blob.blob_id != 11)
            return -1;
        if (blob.length >= sizeof(mode))
            std::memcpy(reinterpret_cast<void*>(blob.data), &mode, sizeof(mode));
        blob.length = sizeof(mode);
        return 0;
    }
    return -1;
}

class CTestBuffer : public IBuffer {
  public:
    eBufferCapability caps() override {
        return BUFFER_CAPABILITY_NONE;
    }
    eBufferType type() override {
        return BUFFER_TYPE_MISC;
    }
    void update(const Hyprutils::Math::CRegion&) override {
        ;
    }
    bool isSynchronous() override {
        return true;
    }
    bool good() override {
        return true;
    }
};

int main() {
    int                           ret = 0;
    SBackendImplementationOptions options{};
    options.backendType              = AQ_BACKEND_NULL;
    auto backend                     = CBackend::create({options}, SBackendOptions{});
    backend->session                 = makeShared<CSession>();
    backend->session->backend        = backend;
    auto drm                         = makeShared<CDRMBackend>(backend);
    drm->gpu                         = makeShared<CSessionDevice>(backend->session, "mock");
    auto conn                        = makeShared<SDRMConnector>();
    conn->backend                    = drm;
    conn->id                         = 3;
    conn->crtc                       = makeShared<SDRMCRTC>();
    conn->crtc->id                   = 4;
    conn->crtc->props.values.mode_id = 8;
    conn->crtc->props.values.active  = 9;
    conn->props.values.crtc_id       = 10;
    conn->props.values.max_bpc       = 12;
    conn->maxBpcBounds               = {8, 12};
    conn->output                     = makeShared<CDRMOutput>("mock", drm, conn);
    auto plane                       = makeShared<SDRMPlane>();
    plane->id                        = 7;
    conn->crtc->primary              = plane;
    for (uint32_t i = 0; i < std::size(plane->props.props); ++i)
        plane->props.props[i] = 100 + i;

    auto buffer  = makeShared<CTestBuffer>();
    buffer->size = {1920, 1080};
    auto fb      = makeShared<CDRMFB>(buffer, drm);
    fb->id       = 17;
    SDRMConnectorCommitData flip{.mainFB = fb, .enabled = true, .committed = COutputState::AQ_OUTPUT_STATE_BUFFER, .modeInfo = mode};
    flip.outputState.maxBpc = 10;

    const auto check = [&](unsigned reads, uint64_t bpc, bool emitted, bool blobbed = false) {
        modeReads = bpcReads = 0;
        CDRMAtomicRequest request(drm);
        request.addConnector(conn, flip);
        EXPECT(request.failed, false);
        EXPECT(modeReads, reads);
        EXPECT(flip.atomic.maxBpc, bpc);
        EXPECT(flip.atomic.maxBpcEmitted, emitted);
        EXPECT(flip.atomic.blobbed, blobbed);
        flip.atomic = {};
    };

    // On takeover, the firmware limit survives only if the modes match.
    check(4, 12, true);
    EXPECT(bpcReads, 2U);
    ++flip.modeInfo.clock;
    check(4, 10, true);
    EXPECT(bpcReads, 0U);
    flip.modeInfo            = mode;
    conn->atomic.propsCached = true;
    conn->atomic.crtcID      = conn->crtc->id;
    conn->atomic.maxBpc      = 10;
    check(0, 10, false);
    flip.test = true;
    check(0, 10, false);
    flip.test = false;

    modeReads            = 0;
    uint32_t       flags = 0;
    CDRMAtomicImpl impl(drm);
    const auto     queued = impl.prepareAsync(conn, flip, flags);
    EXPECT(!!queued, true);
    EXPECT(modeReads, 0U);
    EXPECT(flip.atomic.maxBpcEmitted, false);

    // Clip the blob while preserving the original region for retries.
    SDRMConnectorCommitData damaged{.enabled = true, .committed = COutputState::AQ_OUTPUT_STATE_DAMAGE};
    damaged.outputState.customMode            = makeShared<SOutputMode>();
    damaged.outputState.customMode->pixelSize = buffer->size;
    damaged.damage.add(-5, 0, 10, 10).add(1910, 1070, 20, 20);
    const auto expected = damaged.damage.copy().intersect(Hyprutils::Math::CBox{{}, buffer->size}).getRects();
    EXPECT(impl.prepareConnector(conn, damaged), true);
    EXPECT(damageRects.size(), expected.size());
    if (damageRects.size() == expected.size())
        EXPECT(std::memcmp(damageRects.data(), expected.data(), expected.size() * sizeof(pixman_box32_t)), 0);
    EXPECT(damaged.damage.getExtents().x, -5);

    conn->atomic.maxBpc = 8;
    check(0, 10, true);
    conn->atomic.maxBpc = 12;
    check(4, 12, false);
    ++flip.modeInfo.clock;
    check(4, 10, true);
    conn->maxBpcFailed = true;
    check(0, 0, false);
    conn->maxBpcFailed = false;

    flip.modeInfo = mode;
    readable      = false;
    check(3, 10, true);
    readable = true;
    ++flip.modeInfo.clock;

    // A modeset still needs the comparison even when max_bpc is unavailable.
    conn->props.values.max_bpc = 0;
    check(0, 0, false);
    flip.modeset = true;
    check(4, 0, false, true);
    conn->props.values.max_bpc = 12;
    flip.test                  = true;
    check(4, 10, true, true);
    flip.modeInfo = mode;
    flip.test     = false;
    check(4, 12, true);
    readable = false;
    check(3, 10, true, true);
    flip.enabled = false;
    check(0, 0, false, true);

    fb->id = 0;
    conn->output.reset();
    return ret;
}
