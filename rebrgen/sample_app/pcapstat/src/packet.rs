//! Opens one packet: link -> IP -> TCP / UDP / ICMP. Only the headers are decoded with the generated code, and
//! the payload is what follows them in the packet, so a packet that was cut by the snaplen can be read too.
use crate::gen::{arp, ether, geneve, gre, icmp, ip, link, mpls, tcp, udp, vxlan};
use std::borrow::Cow;
use std::fmt::Write;
use std::net::IpAddr;

pub struct Tcp {
    pub seq: u32,
    pub ack: u32,
    pub window: u16,
    pub syn: bool,
    pub fin: bool,
    pub rst: bool,
    pub ack_flag: bool,
    pub psh: bool,
    pub mss: Option<u16>,
}

pub enum Upper {
    /// not IP: the ether type
    Link(u16),
    Arp,
    Tcp(Tcp),
    Udp,
    Icmp,
    Icmp6,
    /// the protocol number of IP
    Other(u8),
    /// a fragment that is not the first
    Fragment(u8),
}

pub struct View<'p> {
    pub addresses: Option<(IpAddr, IpAddr)>,
    pub ports: Option<(u16, u16)>,
    pub vlan: Option<u16>,
    /// the tunnels around the addresses, from the outside: "gre vxlan 7 "
    pub tunnels: String,
    depth: usize,
    pub upper: Upper,
    /// what follows the last header that was opened
    pub payload: &'p [u8],
    /// the bytes of the payload that were on the wire and are not in the file
    pub missing: usize,
    /// why the next header was not opened
    pub problem: Option<String>,
}

/// link types of pcap
const ETHERNET: u32 = 1;
const RAW: u32 = 101;
const LINUX_SLL: u32 = 113;
const IPV4: u32 = 228;
const IPV6: u32 = 229;

/// ether types that ether.bgn does not have
const MPLS_UNICAST: u16 = 0x8847;
const MPLS_MULTICAST: u16 = 0x8848;
const ETHERNET_BRIDGING: u16 = 0x6558;

/// vxlan.bgn has this number, but the generated constant is private
const VXLAN_PORT: u16 = 4789;
const GENEVE_PORT: u16 = 6081;
/// the IP protocol of GRE
const GRE: u8 = 47;
/// What has more tunnels in tunnels than this is not opened further.
const MAX_DEPTH: usize = 8;

pub fn open(link_type: u32, data: &[u8], wire_len: u32) -> View<'_> {
    let mut view = View {
        addresses: None,
        ports: None,
        vlan: None,
        tunnels: String::new(),
        depth: 0,
        upper: Upper::Link(0),
        payload: data,
        missing: (wire_len as usize).saturating_sub(data.len()),
        problem: None,
    };
    if let Err(problem) = view.open_link(link_type) {
        view.problem = Some(problem);
    }
    view
}

/// `what: error` for the errors of all the generated modules
fn why<E: std::fmt::Display>(what: &'static str) -> impl Fn(E) -> String {
    move |e| format!("{what}: {e}")
}

impl<'p> View<'p> {
    fn open_link(&mut self, link_type: u32) -> Result<(), String> {
        let ether_type = match link_type {
            ETHERNET => return self.open_ethernet(),
            LINUX_SLL => {
                let (header, rest) = link::LinuxSll::decode_slice_direct(self.payload).map_err(why("linux sll"))?;
                self.payload = rest;
                header.protocol
            }
            RAW | IPV4 | IPV6 => match self.payload.first().map(|b| b >> 4) {
                Some(6) => u16::from(ether::EtherType::ipv6),
                _ => u16::from(ether::EtherType::ipv4),
            },
            other => return Err(format!("link type {other} is not supported")),
        };
        self.open_ether_type(ether_type)
    }

    fn open_ethernet(&mut self) -> Result<(), String> {
        let (frame, _) = ether::EthernetFrame::decode_slice_direct(self.payload).map_err(why("ethernet"))?;
        self.vlan = frame.vlan_tag().map(|t| t.vlan_id());
        let ether_type = frame.ether_type2().copied().unwrap_or(frame.ether_type);
        // one variant for each branch of ether.bgn that has `data`: with an ether type, and with a length
        self.payload = match frame.data() {
            Some(ether::EthernetFrameData::V0(Cow::Borrowed(data)) | ether::EthernetFrameData::V1(Cow::Borrowed(data))) => data,
            _ => return Err("ethernet: no data".to_string()),
        };
        self.open_ether_type(ether_type)
    }

    /// The payload is what is in a tunnel: an ethernet frame, or what the ether type says.
    fn enter(&mut self, tunnel: std::fmt::Arguments, payload: &'p [u8], ether_type: u16) -> Result<(), String> {
        let _ = write!(self.tunnels, "{tunnel} ");
        self.depth += 1;
        if self.depth > MAX_DEPTH {
            return Err("too many tunnels".to_string());
        }
        self.payload = payload;
        self.ports = None;
        match ether_type {
            ETHERNET_BRIDGING => self.open_ethernet(),
            _ => self.open_ether_type(ether_type),
        }
    }

    fn open_ether_type(&mut self, ether_type: u16) -> Result<(), String> {
        self.upper = Upper::Link(ether_type);
        if matches!(ether_type, MPLS_UNICAST | MPLS_MULTICAST) {
            let (stack, rest) = mpls::MPLSLabelStack::decode_slice_direct(self.payload).map_err(why("mpls"))?;
            // nothing says what follows the labels: the version of IP is looked at
            let inner = match rest.first().map(|b| b >> 4) {
                Some(4) => ether::EtherType::ipv4,
                Some(6) => ether::EtherType::ipv6,
                _ => return Err("mpls: what follows the labels is not IP".to_string()),
            };
            let label = stack.entries.last().map_or(0, |e| e.label());
            return self.enter(format_args!("mpls {label}"), rest, inner.into());
        }
        match ether::EtherType::from(ether_type) {
            ether::EtherType::ipv4 => self.open_ipv4(),
            ether::EtherType::ipv6 => self.open_ipv6(),
            ether::EtherType::arp => {
                self.upper = Upper::Arp;
                Ok(())
            }
            _ => Ok(()),
        }
    }

    /// The payload is the first `size` bytes of `rest`: what is after them is the padding of the link, and what
    /// is not there was cut.
    fn limit(&mut self, rest: &'p [u8], size: usize) {
        self.payload = &rest[..size.min(rest.len())];
        self.missing = size - self.payload.len();
    }

    fn open_ipv4(&mut self) -> Result<(), String> {
        // IPv4Header and not IPv4Packet: that one needs all of the data
        let (header, rest) = ip::IPv4Header::decode_slice_direct(self.payload).map_err(why("ipv4"))?;
        self.addresses = Some((header.srcAddr.into(), header.dstAddr.into()));
        let header_size = header.ihl() as usize * 4;
        let size = match header.len as usize {
            0 => rest.len() + self.missing, // TCP segmentation offload: the length was not set yet
            total if total < header_size => return Err(format!("ipv4: total length {total} is less than the header")),
            total => total - header_size,
        };
        self.limit(rest, size);
        if header.fragOffset() != 0 {
            self.upper = Upper::Fragment(header.proto.into());
            return Ok(());
        }
        self.open_upper(header.proto)
    }

    fn open_ipv6(&mut self) -> Result<(), String> {
        let (header, rest) = ip::IPv6Header::decode_slice_direct(self.payload).map_err(why("ipv6"))?;
        self.addresses = Some((header.srcAddr.into(), header.dstAddr.into()));
        let size = match header.payloadLen as usize {
            0 => rest.len() + self.missing,
            size => size,
        };
        self.limit(rest, size);
        let mut next = header.nextHeader;
        const FRAGMENT: u8 = 44;
        const DESTINATION_OPTIONS: u8 = 60;
        while matches!(next, ip::ProtocolNumber::HOPOPT | ip::ProtocolNumber::RoutingHeader) || matches!(next.into(), FRAGMENT | DESTINATION_OPTIONS) {
            self.upper = Upper::Other(next.into());
            // the Fragment header has 0 where the length of the others is, and is 8 bytes too
            let (extension, rest) = ip::IPv6ExtCommon::decode_slice_direct(self.payload).map_err(why("ipv6 extension header"))?;
            self.payload = rest;
            if u8::from(next) == FRAGMENT && u16::from_be_bytes([extension.data[0], extension.data[1]]) >> 3 != 0 {
                self.upper = Upper::Fragment(extension.header.nextHeader.into());
                return Ok(());
            }
            next = extension.header.nextHeader;
        }
        self.open_upper(next)
    }

    fn open_upper(&mut self, protocol: ip::ProtocolNumber) -> Result<(), String> {
        self.upper = Upper::Other(protocol.into());
        match protocol {
            ip::ProtocolNumber::TCP => self.open_tcp(),
            ip::ProtocolNumber::UDP => {
                let (header, rest) = udp::UDPHeader::decode_slice_direct(self.payload).map_err(why("udp"))?;
                self.upper = Upper::Udp;
                self.ports = Some((header.src_port, header.dst_port));
                let available = rest.len() + self.missing;
                self.limit(rest, (header.length as usize).saturating_sub(8).min(available));
                match header.dst_port {
                    VXLAN_PORT => {
                        let (header, rest) = vxlan::VXLANHeader::decode_slice_direct(self.payload).map_err(why("vxlan"))?;
                        self.enter(format_args!("vxlan {}", header.vxlan_id()), rest, ETHERNET_BRIDGING)
                    }
                    GENEVE_PORT => {
                        let (header, rest) = geneve::GeneveHeader::decode_slice_direct(self.payload).map_err(why("geneve"))?;
                        self.enter(format_args!("geneve {}", header.vni()), rest, header.protocol_type)
                    }
                    _ => Ok(()),
                }
            }
            ip::ProtocolNumber::IPV4 => self.enter(format_args!("ip"), self.payload, ether::EtherType::ipv4.into()),
            ip::ProtocolNumber::IPV6 => self.enter(format_args!("ip"), self.payload, ether::EtherType::ipv6.into()),
            // ip.bgn has no name for it
            other if u8::from(other) == GRE => {
                // RFC 2784 and the key and the number of RFC 2890; PPTP (version 1) has another header
                let (header, rest) = gre::ExtendedGREPacketHeader::decode_slice_direct(self.payload).map_err(why("gre"))?;
                match header.key() {
                    Some(key) => self.enter(format_args!("gre {key}"), rest, header.protocol_type),
                    None => self.enter(format_args!("gre"), rest, header.protocol_type),
                }
            }
            ip::ProtocolNumber::ICMP => {
                self.upper = Upper::Icmp;
                Ok(())
            }
            ip::ProtocolNumber::ICMPV6 => {
                self.upper = Upper::Icmp6;
                Ok(())
            }
            _ => Ok(()),
        }
    }

    fn open_tcp(&mut self) -> Result<(), String> {
        // TCPHeader fails as a whole for one wrong option, so the fixed part comes first and on its own
        let (fixed, rest) = tcp::TCPHeaderFixed::decode_slice_direct(self.payload).map_err(why("tcp"))?;
        self.ports = Some((fixed.srcPort, fixed.dstPort));
        let mut info = Tcp {
            seq: fixed.seqNum,
            ack: fixed.ackNum,
            window: fixed.windowSize,
            syn: fixed.SYN(),
            fin: fixed.FIN(),
            rst: fixed.RST(),
            ack_flag: fixed.ACK(),
            psh: fixed.PSH(),
            mss: None,
        };
        let options = (fixed.dataOffset() as usize * 4).checked_sub(20).ok_or("tcp: the data offset is less than the header")?;
        if options > rest.len() {
            self.upper = Upper::Tcp(info);
            self.missing += self.payload.len();
            self.payload = &[];
            return Err(format!("tcp: {options} bytes of options, {} are there", rest.len()));
        }
        if info.syn {
            if let Ok((header, _)) = tcp::TCPHeader::decode_slice_direct(self.payload) {
                info.mss = header.options.iter().find_map(|o| o.mss().copied());
            }
        }
        self.upper = Upper::Tcp(info);
        self.payload = &rest[options..];
        Ok(())
    }

    /// The text for the packet, without what a stream told (flow.rs).
    pub fn describe(&self) -> String {
        let text = match &self.upper {
            Upper::Link(ether_type) => format!("ether type 0x{ether_type:04x}"),
            Upper::Arp => match arp::ArpPacket::decode_slice_direct(self.payload) {
                Ok((packet, _)) => {
                    let (from, to) = (dotted(&packet.source_protocol_address), dotted(&packet.target_protocol_address));
                    match packet.operation {
                        arp::Operation::Request => format!("who has {to}? tell {from}"),
                        _ => format!("{from} is at {}", mac(&packet.source_hardware_address)),
                    }
                }
                Err(e) => format!("bad ARP: {e}"),
            },
            Upper::Tcp(t) => {
                let flags: String = [(t.syn, 'S'), (t.fin, 'F'), (t.rst, 'R'), (t.psh, 'P'), (t.ack_flag, '.')].iter().filter(|f| f.0).map(|f| f.1).collect();
                let mss = t.mss.map(|m| format!(" mss {m}")).unwrap_or_default();
                format!("[{flags}] seq {} ack {} win {}{mss} len {}", t.seq, t.ack, t.window, self.payload.len() + self.missing)
            }
            Upper::Udp => format!("len {}", self.payload.len() + self.missing),
            Upper::Icmp => match icmp::ICMPHeader::decode_slice_direct(self.payload) {
                Ok((header, rest)) => {
                    let echo = |name| match icmp::ICMPEcho::decode_slice_direct(rest) {
                        Ok((echo, _)) => format!("{name} id {} seq {}", echo.id, echo.seq),
                        Err(e) => format!("{name}: {e}"),
                    };
                    match icmp::ICMPv4Type::from(header.r#type) {
                        icmp::ICMPv4Type::echo => echo("echo request"),
                        icmp::ICMPv4Type::echo_reply => echo("echo reply"),
                        icmp::ICMPv4Type::dst_unreachable => format!("destination unreachable, code {}", header.code),
                        icmp::ICMPv4Type::time_exceeded => "time exceeded".to_string(),
                        _ => format!("type {} code {}", header.r#type, header.code),
                    }
                }
                Err(e) => format!("bad ICMP: {e}"),
            },
            Upper::Icmp6 => match icmp::ICMPv6Packet::decode_slice_direct(self.payload) {
                Ok((packet, _)) => {
                    let target = packet.neighbor_solicitation().map(|n| n.target_addr).or(packet.neighbor_advertisement().map(|n| n.target_addr));
                    match (icmp::ICMPv6Type::from(packet.header.r#type), target) {
                        (icmp::ICMPv6Type::neighbor_solicitation, Some(t)) => format!("neighbor solicitation, who has {}", IpAddr::from(t)),
                        (icmp::ICMPv6Type::neighbor_advertisement, Some(t)) => format!("neighbor advertisement, {} is here", IpAddr::from(t)),
                        (icmp::ICMPv6Type::echo_request, _) => "echo request".to_string(),
                        (icmp::ICMPv6Type::echo_reply, _) => "echo reply".to_string(),
                        _ => format!("type {} code {}", packet.header.r#type, packet.header.code),
                    }
                }
                Err(e) => format!("bad ICMPv6: {e}"),
            },
            Upper::Other(protocol) => format!("protocol {protocol}"),
            Upper::Fragment(protocol) => format!("fragment of protocol {protocol}"),
        };
        match &self.problem {
            Some(problem) => format!("{text} ({problem})"),
            None => text,
        }
    }

    pub fn name(&self) -> &'static str {
        match self.upper {
            Upper::Link(_) => "link",
            Upper::Arp => "arp",
            Upper::Tcp(_) => "tcp",
            Upper::Udp => "udp",
            Upper::Icmp => "icmp",
            Upper::Icmp6 => "icmp6",
            Upper::Other(_) | Upper::Fragment(_) => "ip",
        }
    }
}

fn dotted(bytes: &[u8]) -> String {
    match <[u8; 4]>::try_from(bytes) {
        Ok(v4) => IpAddr::from(v4).to_string(),
        Err(_) => mac(bytes),
    }
}
fn mac(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect::<Vec<_>>().join(":")
}
