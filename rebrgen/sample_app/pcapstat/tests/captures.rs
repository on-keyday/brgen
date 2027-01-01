//! Runs mkpcap and pcapstat: all formats, packets that were cut, files that end early, and wrong bytes.
use pcapstat::app::Parse;
use pcapstat::capture::Capture;
use pcapstat::flow::Flows;
use pcapstat::packet;
use std::path::PathBuf;
use std::process::{Command, Output};

fn sample(name: &str, arguments: &[&str]) -> PathBuf {
    let path = PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join(name);
    let status = Command::new(env!("CARGO_BIN_EXE_mkpcap")).arg(&path).args(arguments).status().unwrap();
    assert!(status.success());
    path
}
fn stat(path: &PathBuf, arguments: &[&str]) -> Output {
    Command::new(env!("CARGO_BIN_EXE_pcapstat")).args(arguments).arg(path).output().unwrap()
}
fn text(output: &Output) -> String {
    String::from_utf8(output.stdout.clone()).unwrap()
}

/// Everything that pcapstat does with the bytes of a file, without the output. Returns the number of packets.
fn read_all(bytes: &[u8]) -> usize {
    let Ok(mut capture) = Capture::new(bytes) else { return 0 };
    let mut flows = Flows::default();
    let mut packets = 0;
    while let Ok(Some(packet)) = capture.next() {
        let view = packet::open(packet.link, packet.data, packet.wire_len);
        view.describe();
        flows.add(&view, packet.time, packet.wire_len);
        packets += 1;
    }
    packets
}

#[test]
fn every_format_gives_the_same() {
    let expected = text(&stat(&sample("a.pcap", &[]), &[]));
    assert_eq!(expected.lines().count(), 33);
    for wanted in [
        "arp who has 192.168.0.1? tell 192.168.0.10",
        "vlan 42 echo request id 7 seq 1",
        "[2001:db8::1]:53 udp len 32 | dns query AAAA v6.example.com",
        "len 35 | dns query A tcp.example.com",
        "dns response A www0.example.com CNAME cdn.example.net 203.0.113.5",
        "len 48 | tls ClientHello sni=www0.example.com alpn=h2,http/1.1",
        "http GET www0.example.com/index.html",
        "http 200 OK",
    ] {
        assert!(expected.contains(wanted), "no {wanted:?} in\n{expected}");
    }
    for format in ["pcap-be", "pcap-ns", "pcapng", "pcapng-be"] {
        let output = stat(&sample(format, &["--format", format]), &[]);
        assert!(output.status.success());
        assert_eq!(text(&output), expected, "{format}");
    }
}

#[test]
fn packets_in_tunnels() {
    for format in ["pcap", "pcapng-be"] {
        let lines = text(&stat(&sample("tunnels", &["--format", format, "--tunnels", "1"]), &[]));
        assert_eq!(lines.lines().count(), 33 + 8);
        let inner = "192.168.0.10:40003 > 192.168.0.1:53 udp ";
        for wanted in [
            format!("{inner}gre len 33 | dns query A gre.example.com"),
            format!("{inner}gre 77 len 33 | dns query A key.example.com"),
            format!("{inner}vlan 9 vxlan 5001 len 35 | dns query A vxlan.example.com"),
            format!("{inner}geneve 6001 len 36 | dns query A geneve.example.com"),
            format!("{inner}mpls 200 len 34 | dns query A mpls.example.com"),
            format!("{inner}ip len 32 | dns query A ip.example.com"),
            "[2001:db8::10]:40003 > [2001:db8::1]:53 udp ip len 34 | dns query AAAA 6in4.example.com".to_string(),
            format!("{inner}vxlan 1 gre len 34 | dns query A both.example.com"),
        ] {
            assert!(lines.contains(&wanted), "no {wanted:?} in\n{lines}");
        }
    }
    // cut anywhere, a packet is still one line
    for snap_len in 1..160 {
        let output = stat(&sample("cut_tunnels", &["--tunnels", "1", "--snaplen", &snap_len.to_string()]), &[]);
        assert!(output.status.success(), "{snap_len}");
        assert_eq!(text(&output).lines().count(), 33 + 8, "{snap_len}");
    }
}

#[test]
fn tunnels_in_tunnels_end() {
    // IPv4 headers whose payload is the next IPv4 header
    let mut frame = vec![0u8; 12];
    frame.extend([8, 0]);
    for left in (0..100u16).rev() {
        let [high, low] = ((left + 1) * 20).to_be_bytes();
        frame.extend([0x45, 0, high, low, 0, 1, 0, 0, 64, 4, 0, 0, 10, 0, 0, 1, 10, 0, 0, 2]);
    }
    let view = packet::open(1, &frame, frame.len() as u32);
    assert_eq!(view.problem.as_deref(), Some("too many tunnels"));
}

/// The first segment of a ClientHello whose handshake goes on for 5000 bytes more than were sent, with all of its
/// extensions there. `size` is the length of the second (and last) one: 12 is right.
fn hello_that_goes_on(size: u8) -> Vec<u8> {
    let mut body = vec![3, 3];
    body.extend([7; 32]);
    body.extend([0, 0, 2, 0x13, 1, 1, 0]);
    let mut extensions = vec![0, 23, 0, 0]; // extended_main_secret, empty
    extensions.extend([0, 16, 0, size, 0, 10, 9]); // ALPN
    extensions.extend(b"http/1.1x");
    body.extend((extensions.len() as u16).to_be_bytes());
    body.extend(extensions);
    let mut handshake = vec![1, 0];
    handshake.extend((body.len() as u16 + 5000).to_be_bytes());
    handshake.extend(body);
    let mut record = vec![22, 3, 1];
    record.extend((handshake.len() as u16).to_be_bytes());
    record.extend(handshake);
    record
}

#[test]
fn a_wrong_length_is_not_waited_for() {
    let ports = (40000, 443);
    // a length past the end of the extensions: no byte that can still come makes it right
    for size in [13, 200] {
        assert_eq!(pcapstat::app::stream(&hello_that_goes_on(size), ports, false), Parse::Unknown, "{size}");
    }
    // the same ClientHello without its last bytes can still become right
    let good = hello_that_goes_on(12);
    assert!(matches!(pcapstat::app::stream(&good, ports, false), Parse::Found(_)));
    for less in 1..good.len() {
        let mut part = good[..good.len() - less].to_vec();
        if part.len() >= 5 {
            let size = part.len() as u16 - 5;
            part[3..5].copy_from_slice(&size.to_be_bytes()); // the next record would have the rest
        }
        assert_eq!(pcapstat::app::stream(&part, ports, false), Parse::More, "{less}");
    }
}

#[test]
fn the_filters() {
    let path = sample("filter.pcap", &["--sessions", "3"]);
    let count = |arguments: &[&str]| text(&stat(&path, arguments)).lines().count();
    assert_eq!(count(&["--proto", "arp"]), 1);
    assert_eq!(count(&["--host", "192.168.0.1"]), 6);
    assert_eq!(count(&["--port", "443", "--host", "203.0.113.5"]), 33 - 2 + 1);
    assert_eq!(count(&["-c", "--proto", "tls"]), 3);
    assert_eq!(count(&["-c"]), 3 + 3 * 3);
    assert_eq!(stat(&path, &["--proto", "smtp"]).status.code(), Some(2));
}

#[test]
fn packets_cut_by_the_snaplen() {
    // for each length: no failure, and the counts are those of the wire
    let whole = text(&stat(&sample("whole.pcap", &[]), &["-c"]));
    for format in ["pcap", "pcapng"] {
        for snap_len in 1..200 {
            let path = sample("cut.pcap", &["--format", format, "--snaplen", &snap_len.to_string()]);
            let output = stat(&path, &[]);
            assert!(output.status.success(), "{snap_len}");
            assert_eq!(text(&output).lines().count(), 33, "{snap_len}");
        }
    }
    let path = sample("cut.pcap", &["--snaplen", "120"]);
    let lines = text(&stat(&path, &[]));
    assert!(lines.contains("dns response A www0.example.com CNAME cdn.example.net (cut)"), "{lines}");
    let table = text(&stat(&path, &["-c"]));
    for line in whole.lines() {
        let counts = line.split(" packets").next().unwrap();
        assert!(table.contains(counts), "{counts:?} is not in\n{table}");
    }
}

#[test]
fn a_client_hello_cut_after_the_name() {
    // the segment of the second session has the whole ClientHello: 54 bytes of headers, and 97
    let path = sample("hello.pcap", &["--sessions", "2", "--snaplen", "140"]);
    let lines = text(&stat(&path, &["--port", "443"]));
    assert!(lines.contains("tls ClientHello sni=www1.example.com (cut)"), "{lines}");
}

#[test]
fn a_file_that_ends_early() {
    for format in ["pcap", "pcapng"] {
        let bytes = std::fs::read(sample("early", &["--format", format])).unwrap();
        let mut last = 0;
        for size in 0..bytes.len() {
            let packets = read_all(&bytes[..size]);
            assert!(packets >= last && packets <= 33);
            last = packets;
        }
        let path = PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join(format!("early.{format}"));
        std::fs::write(&path, &bytes[..bytes.len() - 10]).unwrap();
        let output = stat(&path, &[]);
        assert_eq!(output.status.code(), Some(1));
        assert_eq!(text(&output).lines().count(), 32);
        assert!(String::from_utf8_lossy(&output.stderr).contains("the file ends inside of the record at offset"), "{output:?}");
    }
}

#[test]
fn wrong_bytes_do_not_panic() {
    let mut random = 0x9E37_79B9_7F4A_7C15u64;
    let mut next = || {
        random ^= random << 13;
        random ^= random >> 7;
        random ^= random << 17;
        random
    };
    for format in ["pcap", "pcapng"] {
        let good = std::fs::read(sample("wrong", &["--format", format, "--body", "100"])).unwrap();
        for _ in 0..20000 {
            let mut bytes = good.clone();
            for _ in 0..next() % 8 + 1 {
                let at = next() as usize % bytes.len();
                bytes[at] = match next() % 4 {
                    0 => 0,
                    1 => 0xff,
                    2 => bytes[at] ^ (1 << (next() % 8)),
                    _ => next() as u8,
                };
            }
            read_all(&bytes);
        }
    }
}

/// The data of the tests of the generators, as the payload of a packet or of a stream.
#[test]
fn the_test_data_of_the_generators() {
    let data = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../test/binary_data");
    // some are bytes, and some are hex text with comments
    let read = |name: &str| {
        let raw = std::fs::read(data.join(name)).unwrap();
        let Ok(text) = String::from_utf8(raw.clone()) else { return raw };
        let digits: String = text.lines().map(|l| l.split('#').next().unwrap()).flat_map(|l| l.chars().filter(|c| !c.is_whitespace())).collect();
        let hex = |i: usize| u8::from_str_radix(digits.get(i..i + 2)?, 16).ok();
        (0..digits.len()).step_by(2).map(hex).collect::<Option<Vec<u8>>>().filter(|b| !b.is_empty()).unwrap_or(raw)
    };
    let dns = |name| pcapstat::app::dns(&read(name)).map(|f| f.text);
    assert_eq!(dns("dns_packet.dat").unwrap(), "query A chrome.cloudflare-dns.com");
    assert_eq!(dns("dns_packet_response.dat").unwrap(), "response A example.com 93.184.216.34");
    assert_eq!(dns("dns_packet_truncated_mid_id.dat"), None);
    let http = |name, ports| match pcapstat::app::stream(&read(name), ports, false) {
        Parse::Found(found) => found.text,
        other => format!("{other:?}"),
    };
    assert_eq!(http("http/http_request.dat", (40000, 80)), "GET a/a");
    assert_eq!(http("http/http_response.dat", (80, 40000)), "200 OK");
    assert_eq!(http("http/http_no_end.dat", (40000, 80)), "More");
    // an IPv4 packet with 8 of its 12 bytes of data: the UDP header is there, and none of its 4 bytes
    let mut frame = vec![0u8; 12];
    frame.extend([8, 0]);
    frame.extend(read("ip/ipv4_packet_data_cut.dat"));
    let view = packet::open(1, &frame, frame.len() as u32);
    assert_eq!((view.ports, view.payload.len(), view.missing), (Some((53, 5353)), 0, 4));
}
