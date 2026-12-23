use embassy_futures::select::{Either, select};
use embassy_time::Timer;
use embassy_usb_driver::{
    Direction, EndpointAddress, EndpointInfo, EndpointType, Speed,
    host::{UsbHostAllocator, UsbHostController, UsbPipe, pipe},
};
use embassy_usb_driver::{
    EndpointInterval,
    host::{AddressSet, DeviceEvent},
};
use embassy_usb_host::{control::SetupPacket as Setup, descriptor::ConfigurationDescriptor};

#[derive(Debug, PartialEq, Eq)]
pub enum Fault {
    Profile,
    Enumeration,
    Pipe,
    Setup(usize),
    Transport,
    Size,
    Line(u8),
    Interrupted,
}
pub const INIT: [(u8, u16); 7] = [(0, 0), (3, 5), (4, 8), (2, 0), (1, 0x303), (0, 1), (0, 2)];
pub fn setup(request: u8, value: u16) -> [u8; 8] {
    let [lo, hi] = value.to_le_bytes();
    [0x40, request, lo, hi, 0, 0, 0, 0]
}
pub fn endpoints(vid: u16, pid: u16, b: &[u8]) -> Result<(u8, u8), Fault> {
    if (vid, pid) != (0x0403, 0x6001)
        || b.len() != 32
        || b[..4] != [9, 2, 32, 0]
        || b[9..11] != [9, 4]
        || b[18..20] != [7, 5]
        || b[25..27] != [7, 5]
    {
        return Err(Fault::Profile);
    }
    let cfg = ConfigurationDescriptor::try_from_slice(b).map_err(|_| Fault::Profile)?;
    let i = cfg.iter_interface().next().ok_or(Fault::Profile)?;
    if cfg.num_interfaces != 1
        || i.interface_number != 0
        || i.alternate_setting != 0
        || i.interface_class != 255
        || i.num_endpoints != 2
    {
        return Err(Fault::Profile);
    }
    let (mut rx, mut tx) = (None, None);
    for e in i.iter_endpoints() {
        if e.transfer_type() != 2
            || e.max_packet_size != 64
            || e.ep_number() == 0
            || e.endpoint_address & 0x70 != 0
        {
            return Err(Fault::Profile);
        }
        if e.is_in() {
            rx = Some(e.ep_number())
        } else {
            tx = Some(e.ep_number())
        }
    }
    rx.zip(tx).ok_or(Fault::Profile)
}
#[derive(Debug, PartialEq, Eq)]
pub struct Packet<'a> {
    pub modem: u8,
    pub line: u8,
    pub bytes: &'a [u8],
}
pub fn decode(b: &[u8]) -> Result<Packet<'_>, Fault> {
    if !(2..=64).contains(&b.len()) {
        return Err(Fault::Size);
    }
    if b[1] & 0x9e != 0 {
        return Err(Fault::Line(b[1]));
    }
    Ok(Packet {
        modem: b[0],
        line: b[1],
        bytes: &b[2..],
    })
}

struct Lease<'a, 'd, C: UsbHostController<'d>>(&'a mut C, core::marker::PhantomData<&'d ()>);
impl<'d, C: UsbHostController<'d>> Drop for Lease<'_, 'd, C> {
    fn drop(&mut self) {
        let mut ids = AddressSet::new();
        ids.insert(1);
        self.0.allocator().device_removed(ids)
    }
}
type Pipe<'d, C, T, D> =
    <<C as UsbHostController<'d>>::Allocator as UsbHostAllocator<'d>>::Pipe<T, D>;
pub struct Port<'a, 'd, C: UsbHostController<'d>> {
    rx: Pipe<'d, C, pipe::Bulk, pipe::In>,
    tx: Pipe<'d, C, pipe::Bulk, pipe::Out>,
    ready: bool,
    _lease: Lease<'a, 'd, C>,
}
fn ep(n: u8, d: Direction, size: u16) -> EndpointInfo {
    EndpointInfo::new(
        EndpointAddress::from_parts(n as usize, d),
        if n == 0 {
            EndpointType::Control
        } else {
            EndpointType::Bulk
        },
        size,
        EndpointInterval::NONE,
    )
}
/// Single device directly on the root port. Re-enumerate only after a fresh connect.
pub async fn connect<'a, 'd, C: UsbHostController<'d>>(
    bus: &'a mut C,
) -> Result<Port<'a, 'd, C>, Fault> {
    match bus.wait_for_device_event().await {
        DeviceEvent::Connected(Speed::Full) => (),
        DeviceEvent::Connected(_) => return Err(Fault::Profile),
        _ => return Err(Fault::Interrupted),
    }
    enumerate(bus).await
}
/// Retry only after a transport error on a previously identified root device.
/// Existing data must be discarded up to the next validated frame boundary.
pub async fn retry<'a, 'd, C: UsbHostController<'d>>(
    bus: &'a mut C,
) -> Result<Port<'a, 'd, C>, Fault> {
    bus.bus_reset().await;
    enumerate(bus).await
}
async fn enumerate<'a, 'd, C: UsbHostController<'d>>(
    bus: &'a mut C,
) -> Result<Port<'a, 'd, C>, Fault> {
    let h = bus.allocator();
    let lease = Lease(bus, core::marker::PhantomData);
    let mut first = h
        .alloc_pipe::<pipe::Control, pipe::InOut>(0, &ep(0, Direction::In, 8), None)
        .map_err(|_| Fault::Pipe)?;
    let mut b = [0; 32];
    let n = first
        .control_in(&Setup::get_device_descriptor(8).to_bytes(), &mut b[..8])
        .await
        .map_err(|_| Fault::Enumeration)?;
    if n != 8 || b[..2] != [18, 1] || !matches!(b[7], 8 | 16 | 32 | 64) {
        return Err(Fault::Enumeration);
    }
    let size = b[7];
    let addr = 1;
    first
        .control_out(&Setup::set_address(addr).to_bytes(), &[])
        .await
        .map_err(|_| Fault::Enumeration)?;
    drop(first);
    Timer::after_millis(2).await;
    let mut ctrl = h
        .alloc_pipe::<pipe::Control, pipe::InOut>(addr, &ep(0, Direction::In, size as u16), None)
        .map_err(|_| Fault::Pipe)?;
    let n = ctrl
        .control_in(&Setup::get_device_descriptor(18).to_bytes(), &mut b[..18])
        .await
        .map_err(|_| Fault::Enumeration)?;
    if n != 18 || b[..2] != [18, 1] || b[7] != size || b[17] != 1 {
        return Err(Fault::Profile);
    }
    let vid = u16::from_le_bytes([b[8], b[9]]);
    let pid = u16::from_le_bytes([b[10], b[11]]);
    let n = ctrl
        .control_in(&Setup::get_config_descriptor(0, 32).to_bytes(), &mut b)
        .await
        .map_err(|_| Fault::Enumeration)?;
    let (i, o) = endpoints(vid, pid, b.get(..n).ok_or(Fault::Size)?)?;
    if b[5] == 0 {
        return Err(Fault::Profile);
    }
    ctrl.control_out(&Setup::set_configuration(b[5]).to_bytes(), &[])
        .await
        .map_err(|_| Fault::Enumeration)?;
    for (k, (r, v)) in INIT.into_iter().enumerate() {
        ctrl.control_out(&setup(r, v), &[])
            .await
            .map_err(|_| Fault::Setup(k))?;
    }
    drop(ctrl);
    Timer::after_millis(300).await;
    let rx = h
        .alloc_pipe::<pipe::Bulk, pipe::In>(addr, &ep(i, Direction::In, 64), None)
        .map_err(|_| Fault::Pipe)?;
    let tx = h
        .alloc_pipe::<pipe::Bulk, pipe::Out>(addr, &ep(o, Direction::Out, 64), None)
        .map_err(|_| Fault::Pipe)?;
    Ok(Port {
        rx,
        tx,
        ready: true,
        _lease: lease,
    })
}
impl<'d, C: UsbHostController<'d>> Port<'_, 'd, C> {
    /// One USB transaction, including status-only packets. A cancelled transfer poisons this port.
    pub async fn receive<'b>(&mut self, b: &'b mut [u8; 64]) -> Result<Packet<'b>, Fault> {
        if !core::mem::take(&mut self.ready) {
            return Err(Fault::Interrupted);
        }
        let n = match select(self._lease.0.wait_for_device_event(), self.rx.request_in(b)).await {
            Either::First(_) => return Err(Fault::Interrupted),
            Either::Second(out) => out.map_err(|_| Fault::Transport)?,
        };
        // Completed packet, even on a UART fault. The caller must discard its partial frame.
        let p = decode(b.get(..n).ok_or(Fault::Size)?);
        self.ready = true;
        p
    }
    pub async fn send(&mut self, data: &[u8]) -> Result<(), Fault> {
        if !core::mem::take(&mut self.ready) {
            return Err(Fault::Interrupted);
        }
        for chunk in data.chunks(64) {
            match select(
                self._lease.0.wait_for_device_event(),
                self.tx.request_out(chunk, false),
            )
            .await
            {
                Either::First(_) => return Err(Fault::Interrupted),
                Either::Second(out) => out.map_err(|_| Fault::Transport)?,
            }
        }
        self.ready = true;
        Ok(())
    }
}
