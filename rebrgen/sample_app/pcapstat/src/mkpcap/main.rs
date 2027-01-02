//! Writes a capture with known traffic, made with the encoders of the generated code.
//!   mkpcap OUT [--format pcap|pcap-be|pcap-ns|pcapng|pcapng-be] [--snaplen N] [--sessions N] [--body BYTES] [--tunnels 1]
use pcapstat::gen::{arp, dns, ether, geneve, gre, http, icmp, ip, link, mpls, pcap, pcapng, tcp, tls, udp, vxlan};
use std::borrow::Cow;
use std::error::Error;
use std::io::{BufWriter, Write};

type Result<T> = std::result::Result<T, Box<dyn Error>>;

const CLIENT: [u8; 4] = [192, 168, 0, 10];
const SERVER: [u8; 4] = [203, 0, 113, 5];
const RESOLVER: [u8; 4] = [192, 168, 0, 1];
const CLIENT6: [u8; 16] = [0x20, 1, 0xd, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10];
const RESOLVER6: [u8; 16] = [0x20, 1, 0xd, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1];

fn frame(ether_type: ether::EtherType, vlan: Option<u16>, payload: &[u8]) -> Result<Vec<u8>> {
    let mut frame = ether::EthernetFrame { dstMac: [2, 0, 0, 0, 0, 2], srcMac: [2, 0, 0, 0, 0, 1], ether_type: ether_type.into(), ..Default::default() };
    if let Some(id) = vlan {
        frame.ether_type = ether::EtherType::vlan.into();
        let mut tag = ether::VlanTag::default();
        tag.set_vlan_id(id)?;
        frame.set_vlan_tag(tag)?;
        frame.set_ether_type2(ether_type.into())?;
    }
    // V0 is the branch of ether.bgn for an ether type, V1 the one for a length
    frame.set_data(ether::EthernetFrameData::V0(payload.into()))?;
    Ok(frame.encode_to_vec()?)
}

fn checksum(parts: &[&[u8]]) -> u16 {
    ip::checkSum(&parts.concat())
}

fn ipv4(source: [u8; 4], target: [u8; 4], protocol: ip::ProtocolNumber, payload: &[u8]) -> Result<Vec<u8>> {
    // `IPv4Header { .., ..Default::default() }` is an error for the formats with bit fields: their storage is private
    let mut header = ip::IPv4Header::default();
    (header.srcAddr, header.dstAddr, header.proto) = (source, target, protocol);
    (header.ttl, header.id) = (64, 1);
    header.set_version(4)?;
    header.set_ihl(5)?;
    header.set_dont_fragment(true)?;
    header.len = u16::try_from(20 + payload.len())?;
    header.checksum = ip::checkSum(&header.encode_to_vec()?);
    let mut packet = ip::IPv4Packet { hdr: header, ..Default::default() };
    packet.data = Cow::Borrowed(payload);
    Ok(packet.encode_to_vec()?)
}

fn ipv6(source: [u8; 16], target: [u8; 16], next: ip::ProtocolNumber, payload: &[u8]) -> Result<Vec<u8>> {
    let mut header = ip::IPv6Header::default();
    (header.srcAddr, header.dstAddr, header.nextHeader, header.hopLimit) = (source, target, next, 64);
    header.set_version(6)?;
    header.payloadLen = u16::try_from(payload.len())?;
    let mut out = header.encode_to_vec()?;
    out.extend_from_slice(payload);
    Ok(out)
}

fn udp_datagram(ports: (u16, u16), payload: &[u8], pseudo: &[u8]) -> Result<Vec<u8>> {
    let header = udp::UDPHeader { src_port: ports.0, dst_port: ports.1, length: u16::try_from(8 + payload.len())?, ..Default::default() };
    let mut datagram = udp::UDPDatagram { header, data: Cow::Borrowed(payload), ..Default::default() };
    datagram.header.checksum = checksum(&[pseudo, &datagram.encode_to_vec()?]);
    Ok(datagram.encode_to_vec()?)
}

fn pseudo4(source: [u8; 4], target: [u8; 4], protocol: ip::ProtocolNumber, length: usize) -> Result<Vec<u8>> {
    Ok(ip::IPv4PseudoHeader { srcAddr: source, dstAddr: target, protocol, length: u16::try_from(length)?, ..Default::default() }.encode_to_vec()?)
}

fn pseudo6(source: [u8; 16], target: [u8; 16], next: ip::ProtocolNumber, length: usize) -> Result<Vec<u8>> {
    let mut header = ip::IPv6ChecksumPseudoHeader::default();
    (header.srcAddr, header.dstAddr, header.upper_layer_length) = (source, target, length as u32);
    header.set_nextHeader(next)?; // no field: it shares a group of bits with the u24 before it
    Ok(header.encode_to_vec()?)
}

struct Segment<'a> {
    from_client: bool,
    port: u16,
    server_port: u16,
    seq: u32,
    ack: u32,
    flags: &'a str,
    payload: &'a [u8],
}

fn segment(s: &Segment) -> Result<Vec<u8>> {
    let (source, target) = if s.from_client { (CLIENT, SERVER) } else { (SERVER, CLIENT) };
    let mut fixed = tcp::TCPHeaderFixed::default();
    (fixed.seqNum, fixed.ackNum, fixed.windowSize) = (s.seq, s.ack, 64240);
    (fixed.srcPort, fixed.dstPort) = if s.from_client { (s.port, s.server_port) } else { (s.server_port, s.port) };
    fixed.set_SYN(s.flags.contains('S'))?;
    fixed.set_ACK(s.flags.contains('.'))?;
    fixed.set_PSH(s.flags.contains('P'))?;
    fixed.set_FIN(s.flags.contains('F'))?;
    let mut options = Vec::new();
    if fixed.SYN() {
        let mut mss = tcp::TCPOption { kind: tcp::TCPOptionKind::MAXIMUM_SEGMENT_SIZE, ..Default::default() };
        mss.set_length(4)?;
        mss.set_mss(1460)?;
        let mut permitted = tcp::TCPOption { kind: tcp::TCPOptionKind::SACK_PERMITTED, ..Default::default() };
        permitted.set_length(2)?;
        let nop = tcp::TCPOption { kind: tcp::TCPOptionKind::NOP, ..Default::default() };
        options = vec![mss, nop.clone(), nop, permitted];
    }
    let size = options.iter().map(|o| Ok(o.encode_to_vec()?.len())).sum::<Result<usize>>()?;
    fixed.set_dataOffset(u8::try_from((20 + size) / 4)?)?;
    let header = tcp::TCPHeader { fixed, options: options.into(), ..Default::default() };
    let mut whole = tcp::TCPSegment { hdr: header, payload: Cow::Borrowed(s.payload), ..Default::default() };
    let bytes = whole.encode_to_vec()?;
    whole.hdr.fixed.checksum = checksum(&[&pseudo4(source, target, ip::ProtocolNumber::TCP, bytes.len())?, &bytes]);
    frame(ether::EtherType::ipv4, None, &ipv4(source, target, ip::ProtocolNumber::TCP, &whole.encode_to_vec()?)?)
}

fn domain_name(text: &str) -> Result<dns::DomainName<'_>> {
    let mut labels = Vec::new();
    for part in text.split('.').chain([""]) {
        let mut label = dns::DNSLabel::default(); // the prefix 0b00
        label.set_label(Cow::Borrowed(part.as_bytes()))?;
        labels.push(label);
    }
    Ok(dns::DomainName { labels: labels.into(), ..Default::default() })
}

// A lifetime and not 'static: a DomainName<'static> cannot become a DomainName<'a> (the type is invariant).
fn pointer<'a>(at: u16) -> Result<dns::DomainName<'a>> {
    let mut label = dns::DNSLabel { prefix: 0b11, ..Default::default() };
    label.set_pointer(at)?;
    Ok(dns::DomainName { labels: vec![label].into(), ..Default::default() })
}

const A: u16 = 1;
const CNAME: u16 = 5;
const AAAA: u16 = 28;

fn dns_query(name: &str, kind: u16) -> Result<dns::DNSMessage<'_>> {
    let mut message = dns::DNSMessage::default();
    message.header.id = 0x1234;
    message.header.set_recursion_desired(true)?;
    message.set_questions(vec![dns::DNSQuestion { name: domain_name(name)?, r#type: kind, class: 1, ..Default::default() }].into())?;
    Ok(message)
}

fn dns_response<'a>(name: &'a str, kind: u16, answers: &[(u16, Vec<u8>)]) -> Result<dns::DNSMessage<'a>> {
    let mut message = dns_query(name, kind)?;
    message.header.set_response(true)?;
    message.header.set_recursion_available(true)?;
    let mut records = Vec::new();
    for (kind, data) in answers {
        let mut record = dns::DNSResourceRecord { name: pointer(12)?, r#type: *kind, class: 1, ttl: 60, ..Default::default() };
        record.set_data(data.clone().into())?;
        records.push(record);
    }
    message.set_answers(records.into())?;
    Ok(message)
}

fn extension(kind: tls::ExtensionType, data: Vec<u8>) -> Result<tls::Extension<'static>> {
    let mut extension = tls::Extension { extension_type: kind, ..Default::default() };
    extension.set_extension_data(data.into())?;
    Ok(extension)
}

/// The bytes of a ClientHello in one record. The lengths of the lists are the bytes of their elements, which
/// nothing fills in: each list is encoded once to know them.
fn client_hello(server: &str) -> Result<Vec<u8>> {
    let mut host = tls::HostName::default();
    host.set_host_name(Cow::Borrowed(server.as_bytes()))?;
    let name = tls::ServerName { name_type: tls::NameType::host_name, name: host, ..Default::default() };
    let names = tls::ServerNameList { length: u16::try_from(name.encode_to_vec()?.len())?, server_name_list: vec![name].into(), ..Default::default() };
    let mut protocols = Vec::new();
    for protocol in ["h2", "http/1.1"] {
        let mut p = tls::ProtocolName::default();
        p.set_name(Cow::Borrowed(protocol.as_bytes()))?;
        protocols.push(p);
    }
    let size = protocols.iter().map(|p| Ok(p.encode_to_vec()?.len())).sum::<Result<usize>>()?;
    let alpn = tls::ProtocolNameList { length: u16::try_from(size)?, protocol_name_list: protocols.into(), ..Default::default() };
    let list = vec![
        extension(tls::ExtensionType::server_name, names.encode_to_vec()?)?,
        extension(tls::ExtensionType::application_layer_protocol_negotiation, alpn.encode_to_vec()?)?,
    ];
    let size = list.iter().map(|e| Ok(e.encode_to_vec()?.len())).sum::<Result<usize>>()?;
    let mut hello = tls::ClientHello { legacy_version: tls::TLSVersion::tls12, random: [7; 32], ..Default::default() };
    hello.cipher_suites.cipher_suites.length = 4;
    hello.cipher_suites.cipher_suites.data = vec![tls::CipherSuite::TLS_AES_128_GCM_SHA256, tls::CipherSuite::TLS_AES_256_GCM_SHA384].into();
    hello.legacy_compression_methods.set_compression_methods(vec![0].into())?;
    hello.extensions = tls::Extensions { length: u16::try_from(size)?, extensions: list.into(), ..Default::default() };
    let body = hello.encode_to_vec()?;
    let mut header = tls::HandshakeHeader::default();
    header.set_msg_type(tls::HandshakeType::client_hello)?;
    header.set_length(u32::try_from(body.len())?)?;
    let mut fragment = header.encode_to_vec()?;
    fragment.extend(body);
    let mut record = tls::TLSRecord { r#type: tls::ContentType::handshake, legacy_version: tls::TLSVersion::tls12, ..Default::default() };
    record.set_fragment(fragment.into())?;
    Ok(record.encode_to_vec()?)
}

fn fields<'a>(list: &[(&'a str, &'a str)]) -> Vec<http::Field<'a>> {
    list.iter().map(|(n, v)| http::Field { name: Cow::Borrowed(n.as_bytes()), ows: Cow::Borrowed(b" "), value: Cow::Borrowed(v.as_bytes()), ..Default::default() }).collect()
}

fn http_request(host: &str, path: &str) -> Result<Vec<u8>> {
    let line = http::RequestLine { method: Cow::Borrowed(b"GET"), path: Cow::Borrowed(path.as_bytes()), version: Cow::Borrowed(b"HTTP/1.1"), ..Default::default() };
    Ok(http::RequestHeader { line, fields: fields(&[("Host", host), ("Accept", "*/*")]).into(), ..Default::default() }.encode_to_vec()?)
}

fn http_response(size: usize) -> Result<Vec<u8>> {
    let line = http::ResponseLine { version: Cow::Borrowed(b"HTTP/1.1"), status: Cow::Borrowed(b"200"), reason: Cow::Borrowed(b"OK"), ..Default::default() };
    let size = size.to_string();
    Ok(http::ResponseHeader { line, fields: fields(&[("Content-Length", &size)]).into(), ..Default::default() }.encode_to_vec()?)
}

struct Writer<W> {
    out: W,
    format: String,
    snap_len: usize,
    time: u64, // microseconds
}

impl<W: Write> Writer<W> {
    fn is_little(&self) -> bool {
        !self.format.ends_with("-be")
    }
    fn section(&self) -> pcapng::SectionState<'static> {
        pcapng::SectionState { is_little: self.is_little(), ..Default::default() }
    }
    fn block(&mut self, kind: u32, body: &[u8]) -> Result<()> {
        let length = u32::try_from(body.len().next_multiple_of(4) + 12)?;
        let mut section = self.section();
        pcapng::BlockHeader { block_type: kind, total_length: length, ..Default::default() }.encode_impl(&mut self.out, &mut section)?;
        self.out.write_all(body)?;
        self.out.write_all(&[0; 3][..body.len().next_multiple_of(4) - body.len()])?;
        self.out.write_all(&if self.is_little() { length.to_le_bytes() } else { length.to_be_bytes() })?;
        Ok(())
    }
    fn start(&mut self, link_type: u32) -> Result<()> {
        if self.format.starts_with("pcapng") {
            let bytes = |v: u32| if self.is_little() { v.to_le_bytes() } else { v.to_be_bytes() };
            let mut body = bytes(0x1A2B3C4D).to_vec();
            body.extend(if self.is_little() { [1, 0, 0, 0] } else { [0, 1, 0, 0] });
            body.extend([0xff; 8]);
            self.block(0x0A0D0D0A, &body)?;
            let description = pcapng::InterfaceDescription { link_type: link_type as u16, snap_len: self.snap_len as u32, ..Default::default() };
            let mut body = Vec::new();
            description.encode_impl(&mut body, &mut self.section())?;
            return self.block(1, &body);
        }
        // the magic is read big-endian, so it is the one that says how the rest is written
        let magic = match self.format.as_str() {
            "pcap" => 0xd4c3b2a1,
            "pcap-ns" => 0x4d3cb2a1,
            "pcap-be" => 0xa1b2c3d4,
            other => return Err(format!("unknown format {other}").into()),
        };
        pcap::PcapHeader { magic, version_major: 2, version_minor: 4, snaplen: self.snap_len as u32, network: link_type, ..Default::default() }.encode(&mut self.out)?;
        Ok(())
    }
    fn packet(&mut self, bytes: &[u8]) -> Result<()> {
        self.time += 100;
        let data = &bytes[..bytes.len().min(self.snap_len)];
        if self.format.starts_with("pcapng") {
            let header = pcapng::EnhancedPacketHeader {
                timestamp_high: (self.time >> 32) as u32,
                timestamp_low: self.time as u32,
                captured_length: data.len() as u32,
                original_length: bytes.len() as u32,
                ..Default::default()
            };
            let mut body = Vec::with_capacity(data.len() + 20);
            header.encode_impl(&mut body, &mut self.section())?;
            body.extend_from_slice(data);
            return self.block(6, &body);
        }
        let hdr = pcap::PcapRecordHeader {
            ts_sec: (self.time / 1_000_000) as u32,
            ts_usec: (self.time % 1_000_000) as u32 * if self.format == "pcap-ns" { 1000 } else { 1 },
            incl_len: data.len() as u32,
            orig_len: bytes.len() as u32,
            ..Default::default()
        };
        let mut state = pcap::PcapState { is_little: self.is_little(), ..Default::default() };
        pcap::PcapRecord { hdr, data: Cow::Borrowed(data), ..Default::default() }.encode_impl(&mut self.out, &mut state)?;
        Ok(())
    }
    fn tcp(&mut self, s: Segment) -> Result<()> {
        self.packet(&segment(&s)?)
    }

    /// SYN, SYN+ACK, ACK, the request, a response of a head and `body` bytes, and both FIN. `swap`: the request
    /// is in two segments, and the second one arrives first.
    fn session(&mut self, port: u16, server_port: u16, request: &[u8], response: &[u8], body: usize, swap: bool) -> Result<()> {
        let to = |seq, ack, flags, payload| Segment { from_client: true, port, server_port, seq, ack, flags, payload };
        let back = |seq, ack, flags, payload| Segment { from_client: false, port, server_port, seq, ack, flags, payload };
        let (c, s) = (0xffff_fff0u32, 5000u32); // the numbers of the client wrap around
        self.tcp(to(c, 0, "S", &[]))?;
        self.tcp(back(s, c.wrapping_add(1), "S.", &[]))?;
        let (c, s) = (c.wrapping_add(1), s + 1);
        self.tcp(to(c, s, ".", &[]))?;
        let middle = request.len() / 2;
        if swap {
            self.tcp(to(c.wrapping_add(middle as u32), s, "P.", &request[middle..]))?;
            self.tcp(to(c, s, ".", &request[..middle]))?;
        } else {
            self.tcp(to(c, s, "P.", request))?;
        }
        let c = c.wrapping_add(request.len() as u32);
        self.tcp(back(s, c, "P.", response))?;
        let mut s = s.wrapping_add(response.len() as u32);
        let block = [b'x'; 1400];
        let mut left = body;
        while left > 0 {
            let size = left.min(block.len());
            self.tcp(back(s, c, ".", &block[..size]))?;
            s = s.wrapping_add(size as u32);
            left -= size;
        }
        self.tcp(back(s, c, "F.", &[]))?;
        self.tcp(to(c, s.wrapping_add(1), "F.", &[]))
    }

    fn udp4(&mut self, to_resolver: bool, port: u16, payload: &[u8]) -> Result<()> {
        let (source, target) = if to_resolver { (CLIENT, RESOLVER) } else { (RESOLVER, CLIENT) };
        let ports = if to_resolver { (port, 53) } else { (53, port) };
        let udp = udp_datagram(ports, payload, &pseudo4(source, target, ip::ProtocolNumber::UDP, payload.len() + 8)?)?;
        self.packet(&frame(ether::EtherType::ipv4, None, &ipv4(source, target, ip::ProtocolNumber::UDP, &udp)?)?)
    }
}

fn one_of_each<W: Write>(w: &mut Writer<W>) -> Result<()> {
    let mut request = arp::ArpPacket { hardware_type: 1, protocol_type: 0x800, operation: arp::Operation::Request, ..Default::default() };
    request.hardware_len = 6;
    request.protocol_len = 4;
    request.source_hardware_address = vec![2, 0, 0, 0, 0, 1].into();
    request.source_protocol_address = CLIENT.to_vec().into();
    request.target_hardware_address = vec![0; 6].into();
    request.target_protocol_address = RESOLVER.to_vec().into();
    // padded to the 60 bytes that a frame has at least
    let mut bytes = frame(ether::EtherType::arp, None, &request.encode_to_vec()?)?;
    bytes.resize(60, 0);
    w.packet(&bytes)?;

    let mut echo = icmp::ICMPv4Packet::default();
    echo.header.r#type = icmp::ICMPv4Type::echo.into();
    echo.set_echo(icmp::ICMPEcho { id: 7, seq: 1, data: Cow::Borrowed(b"ping"), ..Default::default() })?;
    echo.header.checksum = ip::checkSum(&echo.encode_to_vec()?);
    w.packet(&frame(ether::EtherType::ipv4, Some(42), &ipv4(CLIENT, SERVER, ip::ProtocolNumber::ICMP, &echo.encode_to_vec()?)?)?)?;

    // DNS over IPv6, behind a hop-by-hop header
    let message = dns_query("v6.example.com", AAAA)?.encode_to_vec()?;
    let udp = udp_datagram((40001, 53), &message, &pseudo6(CLIENT6, RESOLVER6, ip::ProtocolNumber::UDP, message.len() + 8)?)?;
    let header = ip::IPv6ExtHeader { nextHeader: ip::ProtocolNumber::UDP, ..Default::default() };
    let mut hops = ip::IPv6ExtCommon { header, data: vec![1, 4, 0, 0, 0, 0].into(), ..Default::default() }.encode_to_vec()?;
    hops.extend(udp);
    w.packet(&frame(ether::EtherType::ipv6, None, &ipv6(CLIENT6, RESOLVER6, ip::ProtocolNumber::HOPOPT, &hops)?)?)?;

    // DNS over TCP
    let mut framed = link::DnsOverTcp::default();
    framed.set_message(dns_query("tcp.example.com", A)?.encode_to_vec()?.into())?;
    w.session(40002, 53, &framed.encode_to_vec()?, &[], 0, false)
}

/// One packet for each tunnel that pcapstat opens. Inside of each is a DNS query for the name of the tunnel.
fn tunnels<W: Write>(w: &mut Writer<W>) -> Result<()> {
    const ENDS: ([u8; 4], [u8; 4]) = ([10, 0, 0, 1], [10, 0, 0, 2]);
    const GRE: u8 = 47; // ip.bgn has no name for it
    let query = |name: &str| -> Result<Vec<u8>> {
        let message = dns_query(name, A)?.encode_to_vec()?;
        let udp = udp_datagram((40003, 53), &message, &pseudo4(CLIENT, RESOLVER, ip::ProtocolNumber::UDP, message.len() + 8)?)?;
        ipv4(CLIENT, RESOLVER, ip::ProtocolNumber::UDP, &udp)
    };
    let outer = |protocol, payload: &[u8]| frame(ether::EtherType::ipv4, None, &ipv4(ENDS.0, ENDS.1, protocol, payload)?);
    let outer_udp = |port, payload: &[u8]| outer(ip::ProtocolNumber::UDP, &udp_datagram((50000, port), payload, &pseudo4(ENDS.0, ENDS.1, ip::ProtocolNumber::UDP, payload.len() + 8)?)?);
    let gre_header = |key: Option<u32>, ether_type: u16| -> Result<Vec<u8>> {
        let mut header = gre::ExtendedGREPacketHeader::default();
        header.protocol_type = ether_type;
        if let Some(key) = key {
            header.set_has_key(true)?;
            header.set_key(key)?;
        }
        Ok(header.encode_to_vec()?)
    };
    let vxlan = |id, inner: &[u8]| -> Result<Vec<u8>> {
        let mut header = vxlan::VXLANHeader::default();
        header.set_indicator(true)?;
        header.set_vxlan_id(id)?;
        Ok([&header.encode_to_vec()?, inner].concat())
    };
    let ipv4_type = u16::from(ether::EtherType::ipv4);

    w.packet(&outer(GRE.into(), &[gre_header(None, ipv4_type)?, query("gre.example.com")?].concat())?)?;
    w.packet(&outer(GRE.into(), &[gre_header(Some(77), ipv4_type)?, query("key.example.com")?].concat())?)?;
    w.packet(&outer_udp(4789, &vxlan(5001, &frame(ether::EtherType::ipv4, Some(9), &query("vxlan.example.com")?)?)?)?)?;

    let mut option = geneve::GeneveOption::default();
    option.option_class = 0x0102;
    option.data = Cow::Borrowed(&[1, 2, 3, 4, 5, 6, 7, 8]);
    option.set_option_type(3)?;
    option.set_length(2)?; // in words of 4 bytes: there is no setter of the data that fills it in
    let mut header = geneve::GeneveHeader::default();
    header.protocol_type = 0x6558;
    header.set_vni(6001)?;
    header.set_opt_len(u8::try_from(option.encode_to_vec()?.len() / 4)?)?;
    header.options = vec![option].into();
    w.packet(&outer_udp(6081, &[header.encode_to_vec()?, frame(ether::EtherType::ipv4, None, &query("geneve.example.com")?)?].concat())?)?;

    let mut entries = Vec::new();
    for (label, last) in [(100, false), (200, true)] {
        let mut entry = mpls::MPLS::default();
        entry.set_label(label)?;
        entry.set_ttl(64)?;
        entry.set_s(last)?;
        entries.push(entry);
    }
    let stack = mpls::MPLSLabelStack { entries: entries.into(), ..Default::default() }.encode_to_vec()?;
    w.packet(&frame(0x8847.into(), None, &[stack, query("mpls.example.com")?].concat())?)?;

    // IPv4 in IPv4, IPv6 in IPv4, and a GRE in a VXLAN
    w.packet(&outer(ip::ProtocolNumber::IPV4, &query("ip.example.com")?)?)?;
    let message = dns_query("6in4.example.com", AAAA)?.encode_to_vec()?;
    let udp = udp_datagram((40003, 53), &message, &pseudo6(CLIENT6, RESOLVER6, ip::ProtocolNumber::UDP, message.len() + 8)?)?;
    w.packet(&outer(ip::ProtocolNumber::IPV6, &ipv6(CLIENT6, RESOLVER6, ip::ProtocolNumber::UDP, &udp)?)?)?;
    w.packet(&outer_udp(4789, &vxlan(1, &outer(GRE.into(), &[gre_header(None, ipv4_type)?, query("both.example.com")?].concat())?)?)?)
}

fn main() -> Result<()> {
    let mut arguments = std::env::args().skip(1);
    let out = arguments.next().ok_or("usage: mkpcap OUT [--format F] [--snaplen N] [--sessions N] [--body BYTES] [--tunnels 1]")?;
    let (mut format, mut snap_len, mut sessions, mut body) = ("pcap".to_string(), 262144usize, 1u64, 3000usize);
    let mut with_tunnels = false;
    while let Some(argument) = arguments.next() {
        let value = arguments.next().ok_or(format!("{argument} needs a value"))?;
        match argument.as_str() {
            "--format" => format = value,
            "--snaplen" => snap_len = value.parse()?,
            "--sessions" => sessions = value.parse()?,
            "--body" => body = value.parse()?,
            "--tunnels" => with_tunnels = value == "1",
            _ => return Err(format!("unknown option {argument}").into()),
        }
    }
    let mut w = Writer { out: BufWriter::new(std::fs::File::create(out)?), format, snap_len, time: 1_700_000_000_000_000 };
    w.start(1)?;
    one_of_each(&mut w)?;
    if with_tunnels {
        tunnels(&mut w)?;
    }
    for i in 0..sessions {
        let port = 41000 + (i % 20000) as u16;
        let name = format!("www{}.example.com", i % 100);
        w.udp4(true, port, &dns_query(&name, A)?.encode_to_vec()?)?;
        let alias = domain_name("cdn.example.net")?.encode_to_vec()?;
        w.udp4(false, port, &dns_response(&name, A, &[(CNAME, alias), (A, SERVER.to_vec())])?.encode_to_vec()?)?;
        w.session(port, 443, &client_hello(&name)?, &[0x17, 3, 3, 0, 1, 0], body, i % 2 == 0)?;
        w.session(port, 80, &http_request(&name, "/index.html")?, &http_response(body)?, body, i % 2 == 1)?;
    }
    w.out.flush()?;
    Ok(())
}
