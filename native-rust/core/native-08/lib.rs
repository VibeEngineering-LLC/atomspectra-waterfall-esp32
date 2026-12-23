#![no_std]
#![forbid(unsafe_code)]

//! Ethernet address derivation and sampled LAN state for the S3 profile.
//! Driver startup, stop and failure cannot be inferred from link/IP samples.

/// publish3/main/lan.c:112 uses ESP_MAC_ETH. wf-sd23/sdkconfig:996-1001
/// enables four universal addresses. With Wi-Fi or BT, ESP-IDF 5.4.4
/// components/esp_hw_support/mac_addr.c:401-411 adds three to the last
/// octet only. Reject multicast bases as in mac_addr.c:152-156, and also
/// reject zero inputs or outputs. No fallback to another device's address.
pub fn ethernet_mac(base: &[u8]) -> Option<[u8; 6]> {
    let mut out: [u8; 6] = base.try_into().ok()?;
    if out == [0; 6] || out[0] & 1 != 0 {
        return None;
    }
    out[5] = out[5].wrapping_add(3);
    (out != [0; 6]).then_some(out)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum State {
    Off,
    NoLink,
    Dhcp,
    Online,
}
impl State {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Off => "off",
            Self::NoLink => "no_link",
            Self::Dhcp => "dhcp",
            Self::Online => "online",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Transition {
    pub state: State,
    pub second: u32,
}

/// Eight most recent state changes (publish3/main/lan.c:21, 35-44, 59-71,
/// 200-206). Keep newest first, independent of uptime wraparound.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Lan {
    events: [Transition; 8],
    used: usize,
    address: Option<[u8; 4]>,
}
impl Default for Lan {
    fn default() -> Self {
        Self::new()
    }
}
impl Lan {
    pub const fn new() -> Self {
        Self {
            events: [Transition {
                state: State::Off,
                second: 0,
            }; 8],
            used: 0,
            address: None,
        }
    }
    pub const fn state(&self) -> State {
        self.events[0].state
    }
    pub const fn link(&self) -> bool {
        matches!(self.state(), State::Dhcp | State::Online)
    }
    pub const fn ready(&self) -> bool {
        self.address.is_some()
    }
    pub const fn ipv4(&self) -> Option<[u8; 4]> {
        self.address
    }
    pub fn history(&self) -> &[Transition] {
        &self.events[..self.used]
    }

    /// Pass the address of the active interface, or None if it is down or
    /// the lease is lost. As in lan.c, a zero address does not confer readiness.
    /// A renewed address updates the snapshot even without a state transition.
    pub fn sample(&mut self, link: bool, ipv4: Option<[u8; 4]>, now_sec: u32) -> bool {
        self.address = ipv4.filter(|addr| link && *addr != [0; 4]);
        let state = if !link {
            State::NoLink
        } else if self.ready() {
            State::Online
        } else {
            State::Dhcp
        };
        if state == self.state() {
            return false;
        }
        self.events.rotate_right(1);
        self.events[0] = Transition {
            state,
            second: now_sec,
        };
        self.used = (self.used + 1).min(self.events.len());
        true
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn all_last_octets_without_carry() {
        for last in 0..=255u8 {
            let base = [2, 0, 0, 0, 77, last];
            let got = ethernet_mac(&base).unwrap();
            assert_eq!(&got[..5], &base[..5]);
            assert_eq!(got[5], ((last as u16 + 3) % 256) as u8);
        }
    }
    #[test]
    fn invalid_address() {
        for n in 0..=8 {
            if n != 6 {
                assert_eq!(ethernet_mac(&[2; 8][..n]), None);
            }
        }
        for first in 0..=255u8 {
            assert_eq!(
                ethernet_mac(&[first, 1, 2, 3, 4, 5]).is_some(),
                first & 1 == 0
            );
        }
        assert_eq!(ethernet_mac(&[255; 6]), None);
        assert_eq!(ethernet_mac(&[0; 6]), None);
        assert_eq!(ethernet_mac(&[0, 0, 0, 0, 0, 253]), None);
    }
    #[test]
    fn stale_address_and_renewal() {
        const INITIAL: Lan = Lan::new();
        let mut lan = INITIAL;
        let a = Some([192, 0, 2, 17]);
        let b = Some([192, 0, 2, 18]);
        assert_eq!(lan.state(), State::Off);
        assert!(lan.history().is_empty());
        assert!(!lan.link() && !lan.ready());
        assert!(lan.sample(false, a, 1));
        assert!(!lan.sample(false, b, 2));
        assert_eq!(lan.ipv4(), None);
        assert!(lan.sample(true, Some([0; 4]), 3));
        assert!(lan.link() && !lan.ready());
        assert!(!lan.sample(true, None, 4));
        assert!(lan.sample(true, a, 5));
        assert!(!lan.sample(true, b, 6));
        assert_eq!(lan.ipv4(), b);
        assert!(lan.link() && lan.ready());
        assert!(lan.sample(true, None, 7));
        assert_eq!(lan.ipv4(), None);
        assert!(!lan.ready() && lan.link());
        assert!(lan.sample(true, a, 8));
        assert!(lan.sample(false, a, 9));
        assert!(!lan.ready() && !lan.link());
        assert_eq!(lan.ipv4(), None);
        assert_eq!(lan.history().len(), 6);
        for (t, (state, sec)) in lan.history().iter().zip([
            ("no_link", 9),
            ("online", 8),
            ("dhcp", 7),
            ("online", 5),
            ("dhcp", 3),
            ("no_link", 1),
        ]) {
            assert_eq!((t.state.as_str(), t.second), (state, sec));
        }
    }
    #[test]
    fn eight_transitions_in_arrival_order() {
        let mut lan = Lan::new();
        for i in 0..21u32 {
            let now = i.wrapping_sub(17);
            assert!(lan.sample(i % 2 != 0, None, now));
            assert!(!lan.sample(i % 2 != 0, None, now.wrapping_add(1)));
            assert_eq!(lan.history().len(), ((i + 1) as usize).min(8));
            for (j, t) in lan.history().iter().enumerate() {
                assert_eq!(t.second, now.wrapping_sub(j as u32));
                assert_eq!(
                    t.state,
                    if (i - j as u32).is_multiple_of(2) {
                        State::NoLink
                    } else {
                        State::Dhcp
                    }
                );
            }
        }
    }
}

pub fn dhcp_config() -> embassy_net::Config {
    let mut dhcp = embassy_net::DhcpConfig::default();
    dhcp.hostname = "atomspectra-lan".try_into().ok();
    embassy_net::Config::dhcpv4(dhcp)
}
