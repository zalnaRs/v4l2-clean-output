use std::fs::File;
use std::io;
use std::os::fd::{AsFd, AsRawFd, BorrowedFd, OwnedFd};

use drm::buffer::{Buffer, DrmFourcc};
use drm::control::dumbbuffer::DumbBuffer;
use drm::control::{
    self, connector, crtc, Device as ControlDevice, Event, Mode, ModeTypeFlags, PageFlipFlags,
};
use drm::Device;
use wayland_client::protocol::wl_registry;
use wayland_client::{Connection, Dispatch, EventQueue, Proxy, QueueHandle};
use wayland_protocols::wp::drm_lease::v1::client::wp_drm_lease_connector_v1::WpDrmLeaseConnectorV1;
use wayland_protocols::wp::drm_lease::v1::client::wp_drm_lease_device_v1::WpDrmLeaseDeviceV1;
use wayland_protocols::wp::drm_lease::v1::client::wp_drm_lease_request_v1::WpDrmLeaseRequestV1;
use wayland_protocols::wp::drm_lease::v1::client::wp_drm_lease_v1::WpDrmLeaseV1;
use wayland_protocols::wp::drm_lease::v1::client::{
    wp_drm_lease_connector_v1, wp_drm_lease_device_v1, wp_drm_lease_request_v1, wp_drm_lease_v1,
};

#[derive(Clone, Debug)]
pub struct DisplayConnector {
    pub id: String,
    pub name: String,
}

#[derive(Default)]
struct WaylandState {
    device: Option<WpDrmLeaseDeviceV1>,
    drm_fd: Option<OwnedFd>,
    lease_fd: Option<OwnedFd>,
    lease: Option<WpDrmLeaseV1>,
    connectors: Vec<Connector>,
}

struct Connector {
    proxy: WpDrmLeaseConnectorV1,
    id: u32,
    name: String,
    description: String,
}

impl Dispatch<wl_registry::WlRegistry, ()> for WaylandState {
    fn event(
        state: &mut Self,
        registry: &wl_registry::WlRegistry,
        event: wl_registry::Event,
        _: &(),
        _: &Connection,
        qh: &QueueHandle<Self>,
    ) {
        if let wl_registry::Event::Global {
            name,
            interface,
            version,
        } = event
        {
            if interface == "wp_drm_lease_device_v1" && state.device.is_none() {
                state.device = Some(registry.bind(name, version.min(1), qh, ()));
            }
        }
    }
}

impl Dispatch<WpDrmLeaseDeviceV1, ()> for WaylandState {
    fn event(
        state: &mut Self,
        _: &WpDrmLeaseDeviceV1,
        event: wp_drm_lease_device_v1::Event,
        _: &(),
        _: &Connection,
        _: &QueueHandle<Self>,
    ) {
        match event {
            wp_drm_lease_device_v1::Event::DrmFd { fd } => state.drm_fd = Some(fd),
            wp_drm_lease_device_v1::Event::Connector { id } => {
                state.connectors.push(Connector {
                    proxy: id,
                    id: 0,
                    name: String::new(),
                    description: String::new(),
                });
            }
            wp_drm_lease_device_v1::Event::Done | wp_drm_lease_device_v1::Event::Released => {}
            _ => {}
        }
    }
}

impl Dispatch<WpDrmLeaseConnectorV1, ()> for WaylandState {
    fn event(
        state: &mut Self,
        proxy: &WpDrmLeaseConnectorV1,
        event: wp_drm_lease_connector_v1::Event,
        _: &(),
        _: &Connection,
        _: &QueueHandle<Self>,
    ) {
        let Some(connector) = state
            .connectors
            .iter_mut()
            .find(|connector| connector.proxy.id() == proxy.id())
        else {
            return;
        };
        match event {
            wp_drm_lease_connector_v1::Event::Name { name } => connector.name = name,
            wp_drm_lease_connector_v1::Event::Description { description } => {
                connector.description = description
            }
            wp_drm_lease_connector_v1::Event::ConnectorId { connector_id } => {
                connector.id = connector_id
            }
            wp_drm_lease_connector_v1::Event::Done
            | wp_drm_lease_connector_v1::Event::Withdrawn => {}
            _ => {}
        }
    }
}

impl Dispatch<WpDrmLeaseRequestV1, ()> for WaylandState {
    fn event(
        _: &mut Self,
        _: &WpDrmLeaseRequestV1,
        _: wp_drm_lease_request_v1::Event,
        _: &(),
        _: &Connection,
        _: &QueueHandle<Self>,
    ) {
    }
}

impl Dispatch<WpDrmLeaseV1, ()> for WaylandState {
    fn event(
        state: &mut Self,
        _: &WpDrmLeaseV1,
        event: wp_drm_lease_v1::Event,
        _: &(),
        _: &Connection,
        _: &QueueHandle<Self>,
    ) {
        match event {
            wp_drm_lease_v1::Event::LeaseFd { leased_fd } => state.lease_fd = Some(leased_fd),
            wp_drm_lease_v1::Event::Finished => {}
            _ => {}
        }
    }
}

struct WaylandContext {
    state: WaylandState,
    queue: EventQueue<WaylandState>,
    _connection: Connection,
}

impl WaylandContext {
    fn connect() -> Result<Self, String> {
        let connection = Connection::connect_to_env()
            .map_err(|error| format!("Cannot connect to the Wayland display: {error}"))?;
        let mut queue = connection.new_event_queue();
        let qh = queue.handle();
        let registry = connection.display().get_registry(&qh, ());
        let mut state = WaylandState::default();
        queue
            .roundtrip(&mut state)
            .map_err(|error| format!("Unable to enumerate Wayland globals: {error}"))?;
        if state.device.is_none() {
            return Err("The Wayland compositor does not advertise DRM leasing.".into());
        }
        queue.roundtrip(&mut state).map_err(|error| {
            format!("Unable to enumerate Wayland DRM lease connectors: {error}")
        })?;
        drop(registry);
        Ok(Self {
            state,
            queue,
            _connection: connection,
        })
    }

    fn lease(mut self, connector_name: &str) -> Result<(Self, File, File, String, u32), String> {
        let connector_index = if connector_name == "auto" {
            self.state
                .connectors
                .iter()
                .position(|connector| connector.id != 0)
        } else {
            self.state.connectors.iter().position(|connector| {
                if connector.id == 0 {
                    return false;
                }
                let id = connector.id.to_string();
                let prefixed_id = format!("connector:{id}");
                let label = if connector.description.is_empty() {
                    &connector.name
                } else {
                    &connector.description
                };
                connector_name == id
                    || connector_name == prefixed_id
                    || connector_name == connector.name
                    || connector_name == connector.description
                    || connector_name == label
            })
        }
        .ok_or_else(|| "No matching Wayland DRM lease connector was found.".to_owned())?;

        let connector = &self.state.connectors[connector_index];
        let connector_id = connector.id;
        let display_name = if connector.description.is_empty() {
            connector.name.clone()
        } else {
            connector.description.clone()
        };
        let device = self
            .state
            .device
            .as_ref()
            .ok_or_else(|| "The Wayland DRM lease device disappeared.".to_owned())?
            .clone();
        let connector_proxy = connector.proxy.clone();
        let request = device.create_lease_request(&self.queue.handle(), ());
        request.request_connector(&connector_proxy);
        let lease = request.submit(&self.queue.handle(), ());
        self.state.lease = Some(lease);
        self.queue
            .roundtrip(&mut self.state)
            .map_err(|error| format!("Unable to request DRM lease: {error}"))?;
        let lease_fd =
            self.state.lease_fd.take().ok_or_else(|| {
                format!("The compositor denied the DRM lease for {display_name}.")
            })?;
        let lease_file = File::from(lease_fd);
        let device_fd = match self.state.drm_fd.take() {
            Some(fd) => File::from(fd),
            None => lease_file
                .try_clone()
                .map_err(|error| format!("Unable to duplicate the DRM lease fd: {error}"))?,
        };
        Ok((self, device_fd, lease_file, display_name, connector_id))
    }
}

struct Card(File);

impl AsFd for Card {
    fn as_fd(&self) -> BorrowedFd<'_> {
        self.0.as_fd()
    }
}

impl Device for Card {}
impl ControlDevice for Card {}

pub struct DrmOutput {
    card: Card,
    _wayland: WaylandContext,
    crtc: crtc::Handle,
    mode: Mode,
    width: u32,
    height: u32,
    name: String,
    buffers: [DumbBuffer; 2],
    framebuffers: [drm::control::framebuffer::Handle; 2],
    front: usize,
    back: usize,
}

impl DrmOutput {
    pub fn enumerate() -> Result<Vec<DisplayConnector>, String> {
        let context = WaylandContext::connect()?;
        Ok(context
            .state
            .connectors
            .iter()
            .filter(|connector| connector.id != 0)
            .map(|connector| {
                let id = format!("connector:{}", connector.id);
                DisplayConnector {
                    id,
                    name: if connector.description.is_empty() {
                        if connector.name.is_empty() {
                            format!("connector:{}", connector.id)
                        } else {
                            connector.name.clone()
                        }
                    } else {
                        connector.description.clone()
                    },
                }
            })
            .collect())
    }

    pub fn open(
        connector_name: &str,
        width: u32,
        height: u32,
        refresh_hz: u32,
    ) -> Result<Self, String> {
        let context = WaylandContext::connect()?;
        let (wayland, device_file, lease_file, name, connector_id) =
            context.lease(connector_name)?;
        let card = Card(lease_file);
        let device_card = Card(device_file);
        let leased_resources = card
            .resource_handles()
            .map_err(|error| format!("Unable to query leased DRM resources: {error}"))?;
        let connector = connector::Handle::from(
            std::num::NonZeroU32::new(connector_id)
                .ok_or_else(|| "The selected connector has an invalid DRM ID.".to_owned())?,
        );
        let leased_connector_info = card.get_connector(connector, false).map_err(|error| {
            format!("Unable to query display modes for the leased connector: {error}")
        })?;
        if leased_connector_info.modes().is_empty() {
            return Err("Unable to query display modes for the leased connector.".into());
        }
        let mode = select_mode(leased_connector_info.modes(), width, height, refresh_hz)?;
        let device_connector_info = device_card.get_connector(connector, false).ok();
        let encoders = device_connector_info
            .as_ref()
            .filter(|info| info.encoders().len() > leased_connector_info.encoders().len())
            .map_or_else(|| leased_connector_info.encoders(), |info| info.encoders());
        let topology = match device_card.resource_handles() {
            Ok(resources) => resources,
            Err(_) => card
                .resource_handles()
                .map_err(|error| format!("Unable to query leased DRM resources: {error}"))?,
        };
        let crtc = choose_crtc(&device_card, encoders, &leased_resources, &topology)?;

        let (mode_width, mode_height) = mode.size();
        let output_width = u32::from(mode_width);
        let output_height = u32::from(mode_height);
        let mut allocated_buffers = Vec::with_capacity(2);
        for _ in 0..2 {
            match card.create_dumb_buffer((output_width, output_height), DrmFourcc::Xrgb8888, 32) {
                Ok(buffer) => allocated_buffers.push(buffer),
                Err(error) => {
                    release_buffers(&card, &allocated_buffers, &[]);
                    return Err(format!("DRM dumb-buffer allocation failed: {error}"));
                }
            }
        }
        let buffers = [allocated_buffers[0], allocated_buffers[1]];
        let mut allocated_framebuffers = Vec::with_capacity(2);
        for buffer in &buffers {
            match card.add_framebuffer(buffer, 24, 32) {
                Ok(framebuffer) => allocated_framebuffers.push(framebuffer),
                Err(error) => {
                    release_buffers(&card, &buffers, &allocated_framebuffers);
                    return Err(format!("DRM framebuffer creation failed: {error}"));
                }
            }
        }
        let framebuffers = [allocated_framebuffers[0], allocated_framebuffers[1]];
        let connector_handles = [connector];
        if let Err(error) = card.set_crtc(
            crtc,
            Some(framebuffers[0]),
            (0, 0),
            &connector_handles,
            Some(mode),
        ) {
            release_buffers(&card, &buffers, &framebuffers);
            return Err(format!("Unable to set leased display mode: {error}"));
        }
        Ok(Self {
            card,
            _wayland: wayland,
            crtc,
            mode,
            width: output_width,
            height: output_height,
            name,
            buffers,
            framebuffers,
            front: 0,
            back: 1,
        })
    }

    pub fn width(&self) -> u32 {
        self.width
    }

    pub fn height(&self) -> u32 {
        self.height
    }

    pub fn refresh_hz(&self) -> u32 {
        self.mode.vrefresh()
    }

    pub fn name(&self) -> &str {
        &self.name
    }

    pub fn present(&mut self, bgra: &[u8], vsync: bool) -> Result<(), String> {
        let expected = (self.width as usize)
            .checked_mul(self.height as usize)
            .and_then(|pixels| pixels.checked_mul(4))
            .ok_or_else(|| "Display resolution is too large.".to_owned())?;
        if bgra.len() != expected {
            return Err("Captured frame dimensions do not match the output resolution.".into());
        }

        let pitch = self.buffers[self.back].pitch() as usize;
        let mut mapping = self
            .card
            .map_dumb_buffer(&mut self.buffers[self.back])
            .map_err(|error| format!("Unable to map DRM framebuffer: {error}"))?;
        let row_bytes = self.width as usize * 4;
        if pitch < row_bytes || mapping.len() < pitch * self.height as usize {
            return Err("The DRM framebuffer pitch is smaller than the output frame.".into());
        }
        for row in 0..self.height as usize {
            let source = row * row_bytes;
            let target = row * pitch;
            mapping[target..target + row_bytes].copy_from_slice(&bgra[source..source + row_bytes]);
        }
        drop(mapping);

        let mut flags = PageFlipFlags::EVENT;
        if !vsync {
            flags |= PageFlipFlags::ASYNC;
        }
        self.card
            .page_flip(self.crtc, self.framebuffers[self.back], flags, None)
            .map_err(|error| {
                if vsync {
                    format!("DRM page flip failed: {error}")
                } else {
                    format!("Asynchronous DRM page flip is unsupported or failed: {error}")
                }
            })?;

        let poll_fd = libc::pollfd {
            fd: self.card.0.as_fd().as_raw_fd(),
            events: libc::POLLIN,
            revents: 0,
        };
        let mut poll_fd = poll_fd;
        loop {
            // Polling bounds the wait and makes DRM errors visible to the caller.
            let ready = unsafe { libc::poll(&mut poll_fd, 1, 2000) };
            if ready == 0 {
                return Err("Timed out waiting for the DRM page flip.".into());
            }
            if ready < 0 {
                let error = io::Error::last_os_error();
                if error.kind() == io::ErrorKind::Interrupted {
                    continue;
                }
                return Err(format!("Polling DRM page flip failed: {error}"));
            }
            if poll_fd.revents & (libc::POLLERR | libc::POLLHUP | libc::POLLNVAL) != 0 {
                return Err(
                    "The DRM device became unavailable while waiting for a page flip.".into(),
                );
            }
            let events = self
                .card
                .receive_events()
                .map_err(|error| format!("Handling DRM page flip failed: {error}"))?;
            if events
                .into_iter()
                .any(|event| matches!(event, Event::PageFlip(_)))
            {
                break;
            }
        }
        std::mem::swap(&mut self.front, &mut self.back);
        Ok(())
    }
}

impl Drop for DrmOutput {
    fn drop(&mut self) {
        let _ = self.card.set_crtc(self.crtc, None, (0, 0), &[], None);
        release_buffers(&self.card, &self.buffers, &self.framebuffers);
    }
}

fn release_buffers(
    card: &Card,
    buffers: &[DumbBuffer],
    framebuffers: &[drm::control::framebuffer::Handle],
) {
    for framebuffer in framebuffers {
        let _ = card.destroy_framebuffer(*framebuffer);
    }
    for buffer in buffers {
        let _ = card.destroy_dumb_buffer(*buffer);
    }
}

fn select_mode(
    modes: &[Mode],
    requested_width: u32,
    requested_height: u32,
    requested_refresh: u32,
) -> Result<Mode, String> {
    let preferred = modes
        .iter()
        .find(|mode| mode.mode_type().contains(ModeTypeFlags::PREFERRED))
        .unwrap_or(&modes[0]);
    let (preferred_width, preferred_height) = preferred.size();
    let wanted_width = if requested_width == 0 {
        u32::from(preferred_width)
    } else {
        requested_width
    };
    let wanted_height = if requested_height == 0 {
        u32::from(preferred_height)
    } else {
        requested_height
    };
    let mut selected = None;
    let mut best_distance = u32::MAX;
    for candidate in modes {
        let (candidate_width, candidate_height) = candidate.size();
        if u32::from(candidate_width) != wanted_width
            || u32::from(candidate_height) != wanted_height
        {
            continue;
        }
        let rate = candidate.vrefresh();
        let distance = if requested_refresh != 0 {
            rate.abs_diff(requested_refresh)
        } else if candidate.mode_type().contains(ModeTypeFlags::PREFERRED) {
            0
        } else {
            1
        };
        if distance < best_distance {
            selected = Some(*candidate);
            best_distance = distance;
        }
    }
    let selected = selected.ok_or_else(|| {
        "The selected connector does not support the requested output resolution.".to_owned()
    })?;
    if requested_refresh != 0 && best_distance != 0 {
        return Err(
            "The selected connector does not support the requested refresh rate at that resolution."
                .into(),
        );
    }
    Ok(selected)
}

fn choose_crtc(
    card: &Card,
    encoders: &[drm::control::encoder::Handle],
    leased_resources: &control::ResourceHandles,
    topology: &control::ResourceHandles,
) -> Result<crtc::Handle, String> {
    for encoder_id in encoders {
        let Ok(encoder) = card.get_encoder(*encoder_id) else {
            continue;
        };
        if let Some(current) = encoder.crtc() {
            if leased_resources.crtcs().contains(&current) {
                return Ok(current);
            }
        }
        for crtc in topology.filter_crtcs(encoder.possible_crtcs()) {
            if leased_resources.crtcs().contains(&crtc) {
                return Ok(crtc);
            }
        }
    }
    if leased_resources.crtcs().is_empty() {
        Err("The compositor's DRM lease contains no CRTC. It must lease a compatible encoder and CRTC along with the connector.".into())
    } else if encoders.is_empty() {
        Err("The leased connector has no available DRM encoder.".into())
    } else {
        Err(format!(
            "No compatible DRM CRTC was found among the connector's {} encoder(s) and {} leased CRTC(s).",
            encoders.len(),
            leased_resources.crtcs().len()
        ))
    }
}
