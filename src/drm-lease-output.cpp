#include "drm-lease-output.hpp"

#include "drm-lease-v1-client-protocol.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <stdexcept>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

struct DrmLeaseOutput::Impl {
    struct Connector {
        wp_drm_lease_connector_v1 *proxy{nullptr};
        uint32_t id{0};
        std::string name;
        std::string description;
    };

    struct Buffer {
        uint32_t framebuffer{0};
        uint32_t handle{0};
        uint32_t pitch{0};
        uint64_t size{0};
        uint8_t *mapping{nullptr};
    };

    wl_display *display{nullptr};
    wl_registry *registry{nullptr};
    wp_drm_lease_device_v1 *lease_device{nullptr};
    wp_drm_lease_v1 *lease{nullptr};
    std::vector<Connector> connectors;
    int device_fd{-1};
    int lease_fd{-1};
    uint32_t connector_id{0};
    uint32_t crtc_id{0};
    drmModeModeInfo mode{};
    Buffer buffers[2];
    unsigned front{0};
    unsigned back{1};
    bool flip_done{false};
    bool initialized{false};
    std::string name;

    static void RegistryGlobal(void *data, wl_registry *registry, uint32_t name,
                               const char *interface, uint32_t version)
    {
        auto *self = static_cast<Impl *>(data);
        if (std::strcmp(interface, "wp_drm_lease_device_v1") == 0 && !self->lease_device) {
            self->lease_device = static_cast<wp_drm_lease_device_v1 *>(
                wl_registry_bind(registry, name, &wp_drm_lease_device_v1_interface,
                                 std::min(version, 1u)));
            wp_drm_lease_device_v1_add_listener(self->lease_device, &device_listener, self);
        }
    }

    static void RegistryRemove(void *, wl_registry *, uint32_t) {}

    static void DeviceFd(void *data, wp_drm_lease_device_v1 *, int32_t fd)
    {
        auto *self = static_cast<Impl *>(data);
        self->device_fd = fd;
    }

    static void DeviceConnector(void *data, wp_drm_lease_device_v1 *,
                                wp_drm_lease_connector_v1 *connector)
    {
        auto *self = static_cast<Impl *>(data);
        self->connectors.push_back({connector, 0, {}, {}});
        wp_drm_lease_connector_v1_add_listener(connector, &connector_listener, self);
    }

    static void DeviceDone(void *, wp_drm_lease_device_v1 *) {}
    static void DeviceReleased(void *, wp_drm_lease_device_v1 *) {}

    static void ConnectorName(void *data, wp_drm_lease_connector_v1 *proxy, const char *name)
    {
        auto *connector = FindConnector(static_cast<Impl *>(data), proxy);
        if (connector)
            connector->name = name;
    }

    static void ConnectorDescription(void *data, wp_drm_lease_connector_v1 *proxy,
                                     const char *description)
    {
        auto *connector = FindConnector(static_cast<Impl *>(data), proxy);
        if (connector)
            connector->description = description;
    }

    static void ConnectorId(void *data, wp_drm_lease_connector_v1 *proxy, uint32_t id)
    {
        auto *connector = FindConnector(static_cast<Impl *>(data), proxy);
        if (connector)
            connector->id = id;
    }

    static void ConnectorDone(void *, wp_drm_lease_connector_v1 *) {}
    static void ConnectorWithdrawn(void *, wp_drm_lease_connector_v1 *) {}

    static void LeaseFd(void *data, wp_drm_lease_v1 *, int32_t fd)
    {
        static_cast<Impl *>(data)->lease_fd = fd;
    }

    static void LeaseFinished(void *, wp_drm_lease_v1 *) {}

    static void PageFlip(int, unsigned, unsigned, unsigned, void *data)
    {
        static_cast<Impl *>(data)->flip_done = true;
    }

    static Connector *FindConnector(Impl *self, wp_drm_lease_connector_v1 *proxy)
    {
        const auto it = std::find_if(self->connectors.begin(), self->connectors.end(),
            [proxy](const Connector &connector) { return connector.proxy == proxy; });
        return it == self->connectors.end() ? nullptr : &*it;
    }

    inline static const wl_registry_listener registry_listener{
        RegistryGlobal, RegistryRemove};
    inline static const wp_drm_lease_device_v1_listener device_listener{
        DeviceFd, DeviceConnector, DeviceDone, DeviceReleased};
    inline static const wp_drm_lease_connector_v1_listener connector_listener{
        ConnectorName, ConnectorDescription, ConnectorId, ConnectorDone, ConnectorWithdrawn};
    inline static const wp_drm_lease_v1_listener lease_listener{
        LeaseFd, LeaseFinished};

    bool Connect(std::string &error)
    {
        if (display)
            return true;
        display = wl_display_connect(nullptr);
        if (!display) {
            error = "Cannot connect to the Wayland display.";
            return false;
        }
        registry = wl_display_get_registry(display);
        wl_registry_add_listener(registry, &registry_listener, this);
        if (wl_display_roundtrip(display) < 0 || !lease_device) {
            error = "The Wayland compositor does not advertise DRM leasing.";
            return false;
        }
        if (wl_display_roundtrip(display) < 0) {
            error = "Unable to enumerate Wayland DRM lease connectors.";
            return false;
        }
        return true;
    }

    static uint32_t ModeRefreshHz(const drmModeModeInfo &candidate)
    {
        if (candidate.vrefresh > 0)
            return static_cast<uint32_t>(candidate.vrefresh);
        return 0;
    }

    bool SelectMode(drmModeConnector *connector, uint32_t width, uint32_t height,
                    uint32_t refresh_hz, std::string &error)
    {
        const drmModeModeInfo *first_preferred = nullptr;
        for (int i = 0; i < connector->count_modes; ++i) {
            if (connector->modes[i].type & DRM_MODE_TYPE_PREFERRED) {
                first_preferred = &connector->modes[i];
                break;
            }
        }
        if (!first_preferred)
            first_preferred = &connector->modes[0];

        const uint32_t wanted_width = width ? width : first_preferred->hdisplay;
        const uint32_t wanted_height = height ? height : first_preferred->vdisplay;
        const drmModeModeInfo *selected = nullptr;
        uint64_t best_distance = std::numeric_limits<uint64_t>::max();
        for (int i = 0; i < connector->count_modes; ++i) {
            const auto &candidate = connector->modes[i];
            if (candidate.hdisplay != wanted_width || candidate.vdisplay != wanted_height)
                continue;
            const uint32_t rate = ModeRefreshHz(candidate);
            const uint64_t distance = refresh_hz
                ? (rate > refresh_hz ? rate - refresh_hz : refresh_hz - rate)
                : ((candidate.type & DRM_MODE_TYPE_PREFERRED) ? 0 : 1);
            if (distance < best_distance) {
                best_distance = distance;
                selected = &candidate;
            }
        }
        if (!selected) {
            error = "The selected connector does not support the requested output resolution.";
            return false;
        }
        if (refresh_hz && best_distance != 0) {
            error = "The selected connector does not support the requested refresh rate at that resolution.";
            return false;
        }
        mode = *selected;
        return true;
    }

    bool CreateBuffer(Buffer &buffer, std::string &error)
    {
        drm_mode_create_dumb create{};
        create.width = mode.hdisplay;
        create.height = mode.vdisplay;
        create.bpp = 32;
        if (drmIoctl(lease_fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0) {
            error = "DRM dumb-buffer allocation failed: " + std::string(std::strerror(errno));
            return false;
        }
        buffer.handle = create.handle;
        buffer.pitch = create.pitch;
        buffer.size = create.size;
        if (drmModeAddFB(lease_fd, mode.hdisplay, mode.vdisplay, 24, 32,
                         buffer.pitch, buffer.handle, &buffer.framebuffer) != 0) {
            error = "DRM framebuffer creation failed: " + std::string(std::strerror(errno));
            return false;
        }
        drm_mode_map_dumb map{};
        map.handle = buffer.handle;
        if (drmIoctl(lease_fd, DRM_IOCTL_MODE_MAP_DUMB, &map) != 0) {
            error = "DRM buffer mapping failed: " + std::string(std::strerror(errno));
            return false;
        }
        void *mapping = mmap(nullptr, buffer.size, PROT_READ | PROT_WRITE,
                             MAP_SHARED, lease_fd, map.offset);
        if (mapping == MAP_FAILED) {
            buffer.mapping = nullptr;
            error = "Unable to map DRM framebuffer: " + std::string(std::strerror(errno));
            return false;
        }
        buffer.mapping = static_cast<uint8_t *>(mapping);
        return true;
    }

    bool ChooseCrtc(drmModeConnector *connector, drmModeRes *leased_resources,
                    drmModeRes *device_resources,
                    std::string &error)
    {
        drmModeRes *topology = device_resources && device_resources->count_crtcs
            ? device_resources : leased_resources;
        std::vector<uint32_t> encoder_ids;
        if (connector->encoder_id)
            encoder_ids.push_back(connector->encoder_id);
        for (int i = 0; i < connector->count_encoders; ++i) {
            const uint32_t id = connector->encoders[i];
            if (std::find(encoder_ids.begin(), encoder_ids.end(), id) == encoder_ids.end())
                encoder_ids.push_back(id);
        }

        for (const uint32_t encoder_id : encoder_ids) {
            drmModeEncoder *encoder = device_fd >= 0
                ? drmModeGetEncoder(device_fd, encoder_id) : nullptr;
            if (!encoder)
                encoder = drmModeGetEncoder(lease_fd, encoder_id);
            if (!encoder)
                continue;
            if (encoder->crtc_id) {
                for (int i = 0; i < leased_resources->count_crtcs; ++i) {
                    if (leased_resources->crtcs[i] == encoder->crtc_id) {
                        crtc_id = encoder->crtc_id;
                        drmModeFreeEncoder(encoder);
                        return true;
                    }
                }
            }
            for (int i = 0; i < topology->count_crtcs && i < 32; ++i) {
                const uint32_t candidate = topology->crtcs[i];
                bool leased = false;
                for (int j = 0; j < leased_resources->count_crtcs; ++j) {
                    if (leased_resources->crtcs[j] == candidate) {
                        leased = true;
                        break;
                    }
                }
                if (leased && (encoder->possible_crtcs & (1u << i))) {
                    crtc_id = candidate;
                    drmModeFreeEncoder(encoder);
                    return true;
                }
            }
            drmModeFreeEncoder(encoder);
        }

        if (leased_resources->count_crtcs == 0) {
            error = "The compositor's DRM lease contains no CRTC. It must lease a compatible "
                    "encoder and CRTC along with the connector.";
        } else if (encoder_ids.empty()) {
            error = "The leased connector has no available DRM encoder.";
        } else {
            error = "No compatible DRM CRTC was found among the connector's " +
                    std::to_string(encoder_ids.size()) + " encoder(s) and " +
                    std::to_string(leased_resources->count_crtcs) + " leased CRTC(s).";
        }
        return false;
    }

    bool AcquireLease(Connector &connector, std::string &error)
    {
        auto *request = wp_drm_lease_device_v1_create_lease_request(lease_device);
        wp_drm_lease_request_v1_request_connector(request, connector.proxy);
        lease_fd = -1;
        lease = wp_drm_lease_request_v1_submit(request);
        wp_drm_lease_v1_add_listener(lease, &lease_listener, this);
        if (wl_display_roundtrip(display) < 0 || lease_fd < 0) {
            error = "The compositor denied the DRM lease for " +
                    (connector.description.empty() ? connector.name : connector.description) + ".";
            return false;
        }
        connector_id = connector.id;
        name = connector.description.empty() ? connector.name : connector.description;
        return true;
    }
};

DrmLeaseOutput::DrmLeaseOutput() : impl_(std::make_unique<Impl>()) {}

DrmLeaseOutput::~DrmLeaseOutput()
{
    Close();
}

bool DrmLeaseOutput::Enumerate(std::vector<DisplayConnector> &connectors,
                               std::string &error)
{
    if (!impl_->Connect(error))
        return false;
    connectors.clear();
    for (const auto &connector : impl_->connectors) {
        if (connector.id == 0)
            continue;
        const std::string id = "connector:" + std::to_string(connector.id);
        const std::string label = connector.description.empty()
            ? (connector.name.empty() ? id : connector.name)
            : connector.description;
        connectors.push_back({id, label});
    }
    return true;
}

bool DrmLeaseOutput::Open(const std::string &connector_name, uint32_t width,
                          uint32_t height, uint32_t refresh_hz, std::string &error)
{
    if (!impl_->Connect(error))
        return false;
    auto it = impl_->connectors.begin();
    if (connector_name != "auto") {
        it = std::find_if(impl_->connectors.begin(), impl_->connectors.end(),
            [&connector_name](const Impl::Connector &connector) {
                const std::string id = "connector:" + std::to_string(connector.id);
                const std::string numeric_id = std::to_string(connector.id);
                const std::string label = connector.description.empty()
                    ? connector.name : connector.description;
                return connector_name == id || connector_name == connector.name ||
                       connector_name == numeric_id ||
                       connector_name == connector.description || connector_name == label;
            });
    } else if (it != impl_->connectors.end()) {
        it = std::find_if(impl_->connectors.begin(), impl_->connectors.end(),
                          [](const Impl::Connector &connector) { return connector.id != 0; });
    }
    if (it == impl_->connectors.end() || it->id == 0) {
        error = "No matching Wayland DRM lease connector was found.";
        return false;
    }
    if (!impl_->AcquireLease(*it, error))
        return false;

    drmModeRes *resources = drmModeGetResources(impl_->lease_fd);
    if (!resources) {
        error = "Unable to query leased DRM resources: " + std::string(std::strerror(errno));
        return false;
    }
    drmModeRes *device_resources = impl_->device_fd >= 0
        ? drmModeGetResources(impl_->device_fd) : nullptr;
    drmModeConnector *connector = drmModeGetConnector(impl_->lease_fd, impl_->connector_id);
    if (!connector || connector->count_modes == 0) {
        error = "Unable to query display modes for the leased connector.";
        if (connector)
            drmModeFreeConnector(connector);
        if (device_resources)
            drmModeFreeResources(device_resources);
        drmModeFreeResources(resources);
        return false;
    }

    drmModeConnector *device_connector = impl_->device_fd >= 0
        ? drmModeGetConnector(impl_->device_fd, impl_->connector_id) : nullptr;
    drmModeConnector *encoder_connector = device_connector &&
        device_connector->count_encoders > connector->count_encoders
        ? device_connector : connector;
    bool ok = impl_->SelectMode(connector, width, height, refresh_hz, error) &&
              impl_->ChooseCrtc(encoder_connector, resources, device_resources, error);
    if (device_connector)
        drmModeFreeConnector(device_connector);
    drmModeFreeConnector(connector);
    if (device_resources)
        drmModeFreeResources(device_resources);
    drmModeFreeResources(resources);
    if (!ok)
        return false;

    if (!impl_->CreateBuffer(impl_->buffers[0], error) ||
        !impl_->CreateBuffer(impl_->buffers[1], error))
        return false;
    impl_->front = 0;
    impl_->back = 1;
    uint32_t connector_id = impl_->connector_id;
    if (drmModeSetCrtc(impl_->lease_fd, impl_->crtc_id,
                       impl_->buffers[impl_->front].framebuffer, 0, 0,
                       &connector_id, 1, &impl_->mode) != 0) {
        error = "Unable to set leased display mode: " + std::string(std::strerror(errno));
        return false;
    }
    impl_->initialized = true;
    return true;
}

bool DrmLeaseOutput::Present(const std::vector<uint8_t> &bgra, bool vsync,
                             std::string &error)
{
    if (!impl_->initialized) {
        error = "Display output is not initialized.";
        return false;
    }
    const size_t expected = static_cast<size_t>(impl_->mode.hdisplay) *
                            impl_->mode.vdisplay * 4;
    if (bgra.size() != expected) {
        error = "Captured frame dimensions do not match the output resolution.";
        return false;
    }
    auto &buffer = impl_->buffers[impl_->back];
    const size_t row_bytes = static_cast<size_t>(impl_->mode.hdisplay) * 4;
    for (uint32_t row = 0; row < impl_->mode.vdisplay; ++row) {
        std::memcpy(buffer.mapping + static_cast<size_t>(row) * buffer.pitch,
                    bgra.data() + static_cast<size_t>(row) * row_bytes, row_bytes);
    }

    impl_->flip_done = false;
    const uint32_t flags = DRM_MODE_PAGE_FLIP_EVENT |
        (vsync ? 0u : DRM_MODE_PAGE_FLIP_ASYNC);
    if (drmModePageFlip(impl_->lease_fd, impl_->crtc_id, buffer.framebuffer,
                        flags, impl_.get()) != 0) {
        error = std::string(vsync ? "DRM page flip failed: " :
                                    "Asynchronous DRM page flip is unsupported or failed: ") +
                std::strerror(errno);
        return false;
    }
    drmEventContext event_context{};
    event_context.version = DRM_EVENT_CONTEXT_VERSION;
    event_context.page_flip_handler = Impl::PageFlip;
    pollfd descriptor{impl_->lease_fd, POLLIN, 0};
    while (!impl_->flip_done) {
        int ready;
        do {
            ready = poll(&descriptor, 1, 2000);
        } while (ready < 0 && errno == EINTR);
        if (ready <= 0) {
            error = ready == 0 ? "Timed out waiting for the DRM page flip."
                               : "Polling DRM page flip failed: " + std::string(std::strerror(errno));
            return false;
        }
        if (drmHandleEvent(impl_->lease_fd, &event_context) != 0) {
            error = "Handling DRM page flip failed: " + std::string(std::strerror(errno));
            return false;
        }
    }

    std::swap(impl_->front, impl_->back);
    return true;
}

void DrmLeaseOutput::Close()
{
    if (!impl_)
        return;
    if (impl_->lease_fd >= 0 && impl_->initialized)
        drmModeSetCrtc(impl_->lease_fd, impl_->crtc_id, 0, 0, 0, nullptr, 0, nullptr);
    for (auto &buffer : impl_->buffers) {
        if (buffer.mapping)
            munmap(buffer.mapping, buffer.size);
        if (impl_->lease_fd >= 0 && buffer.framebuffer)
            drmModeRmFB(impl_->lease_fd, buffer.framebuffer);
        if (impl_->lease_fd >= 0 && buffer.handle) {
            drm_mode_destroy_dumb destroy{};
            destroy.handle = buffer.handle;
            drmIoctl(impl_->lease_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
        }
        buffer = {};
    }
    impl_->initialized = false;
    if (impl_->lease_fd >= 0)
        close(impl_->lease_fd);
    impl_->lease_fd = -1;
    if (impl_->device_fd >= 0)
        close(impl_->device_fd);
    impl_->device_fd = -1;
    if (impl_->lease) {
        wp_drm_lease_v1_destroy(impl_->lease);
        impl_->lease = nullptr;
    }
    for (auto &connector : impl_->connectors) {
        if (connector.proxy)
            wp_drm_lease_connector_v1_destroy(connector.proxy);
    }
    impl_->connectors.clear();
    if (impl_->lease_device) {
        wp_drm_lease_device_v1_destroy(impl_->lease_device);
        impl_->lease_device = nullptr;
    }
    if (impl_->registry) {
        wl_registry_destroy(impl_->registry);
        impl_->registry = nullptr;
    }
    if (impl_->display) {
        wl_display_disconnect(impl_->display);
        impl_->display = nullptr;
    }
}

uint32_t DrmLeaseOutput::Width() const
{
    return impl_->mode.hdisplay;
}

uint32_t DrmLeaseOutput::Height() const
{
    return impl_->mode.vdisplay;
}

uint32_t DrmLeaseOutput::RefreshHz() const
{
    return Impl::ModeRefreshHz(impl_->mode);
}

std::string DrmLeaseOutput::Name() const
{
    return impl_->name;
}
