use pcapstat::capture::Capture;
use pcapstat::flow::{Conversation, Flows, Key};
use pcapstat::packet;
use std::io::{BufWriter, Read, Write};
use std::net::IpAddr;
use std::process::ExitCode;

const USAGE: &str = "usage: pcapstat [options] FILE        (FILE can be - for the standard input)
  -c, --conversations   a table of the conversations, instead of a line per packet
  -q, --quiet           no output but the numbers of --stats
  -s, --stats           packets, speed and the largest use of memory, on the standard error
      --host ADDRESS    only packets from or to the address
      --port PORT       only packets from or to the port
      --proto NAME      only arp, icmp, icmp6, tcp, udp, dns, tls or http
Exit code: 0, 1 when the file is broken or ends in a record (what is before it is written), 2 for wrong options.";

#[derive(Default)]
struct Options {
    file: String,
    conversations: bool,
    quiet: bool,
    stats: bool,
    host: Option<IpAddr>,
    port: Option<u16>,
    protocol: Option<String>,
}

fn options() -> Result<Options, String> {
    const PROTOCOLS: &[&str] = &["arp", "icmp", "icmp6", "tcp", "udp", "dns", "tls", "http"];
    let mut options = Options::default();
    let mut arguments = std::env::args().skip(1);
    while let Some(argument) = arguments.next() {
        let mut value = || arguments.next().ok_or(format!("{argument} needs a value"));
        match argument.as_str() {
            "-c" | "--conversations" => options.conversations = true,
            "-q" | "--quiet" => options.quiet = true,
            "-s" | "--stats" => options.stats = true,
            "--host" => options.host = Some(value()?.parse().map_err(|_| "--host needs an IP address")?),
            "--port" => options.port = Some(value()?.parse().map_err(|_| "--port needs a number up to 65535")?),
            "--proto" => {
                let name = value()?;
                if !PROTOCOLS.contains(&name.as_str()) {
                    return Err(format!("--proto {name}: one of {}", PROTOCOLS.join(", ")));
                }
                options.protocol = Some(name);
            }
            "-h" | "--help" => return Err(String::new()),
            other if other.starts_with('-') && other != "-" => return Err(format!("unknown option {other}")),
            _ if options.file.is_empty() => options.file = argument,
            _ => return Err("more than one file".to_string()),
        }
    }
    if options.file.is_empty() {
        return Err("no file".to_string());
    }
    Ok(options)
}

impl Options {
    fn wants(&self, addresses: Option<(IpAddr, IpAddr)>, ports: Option<(u16, u16)>, name: &str, application: Option<&str>) -> bool {
        self.host.is_none_or(|h| addresses.is_some_and(|(a, b)| a == h || b == h))
            && self.port.is_none_or(|p| ports.is_some_and(|(a, b)| a == p || b == p))
            && self.protocol.as_deref().is_none_or(|p| p == name || Some(p) == application)
    }
}

fn clock(time: u64) -> String {
    let seconds = time / 1_000_000_000;
    format!("{:02}:{:02}:{:02}.{:06}", seconds / 3600 % 24, seconds / 60 % 60, seconds % 60, time % 1_000_000_000 / 1000)
}

fn end(address: IpAddr, port: Option<u16>) -> String {
    match (address, port) {
        (IpAddr::V6(a), Some(port)) => format!("[{a}]:{port}"),
        (a, Some(port)) => format!("{a}:{port}"),
        (a, None) => a.to_string(),
    }
}

fn write_conversations(out: &mut impl Write, flows: &Flows, options: &Options) -> std::io::Result<()> {
    let mut rows: Vec<(&Key, &Conversation)> = flows.table.iter().filter(|(k, c)| options.wants(Some((k.a.0, k.b.0)), Some((k.a.1, k.b.1)), k.protocol, c.application)).collect();
    rows.sort_by_key(|(k, c)| (std::cmp::Reverse(c.counts[0].bytes + c.counts[1].bytes), c.first, k.a, k.b));
    for (key, c) in rows {
        let (from, to) = if c.a_first { (key.a, key.b) } else { (key.b, key.a) };
        let port = |p| matches!(key.protocol, "tcp" | "udp").then_some(p);
        writeln!(
            out,
            "{:<5} {} -> {}  {} packets {} bytes ->  {} packets {} bytes <-  {:.6} s  {} {}",
            c.application.unwrap_or(key.protocol),
            end(from.0, port(from.1)),
            end(to.0, port(to.1)),
            c.counts[0].packets,
            c.counts[0].bytes,
            c.counts[1].packets,
            c.counts[1].bytes,
            (c.last - c.first) as f64 / 1e9,
            if c.application.is_some() { key.protocol } else { "" },
            c.name.as_deref().unwrap_or(""),
        )?;
    }
    Ok(())
}

fn run(options: &Options) -> Result<bool, Box<dyn std::error::Error>> {
    let input: Box<dyn Read> = match options.file.as_str() {
        "-" => Box::new(std::io::stdin().lock()),
        name => Box::new(std::fs::File::open(name).map_err(|e| format!("{name}: {e}"))?),
    };
    let start = std::time::Instant::now();
    let mut out = BufWriter::new(std::io::stdout().lock());
    let mut capture = Capture::new(input)?;
    let mut flows = Flows::default();
    let mut packets = 0u64;
    let mut whole = true;
    let lines = !options.quiet && !options.conversations;
    loop {
        let packet = match capture.next() {
            Ok(Some(packet)) => packet,
            Ok(None) => break,
            Err(e) => {
                out.flush()?;
                eprintln!("pcapstat: {}: after {packets} packets: {e}", options.file);
                whole = false;
                break;
            }
        };
        packets += 1;
        let view = packet::open(packet.link, packet.data, packet.wire_len);
        let (conversation, found) = flows.add(&view, packet.time, packet.wire_len);
        if !lines || !options.wants(view.addresses, view.ports, view.name(), conversation.and_then(|c| c.application)) {
            continue;
        }
        let (from, to) = match view.addresses {
            Some((a, b)) => (end(a, view.ports.map(|p| p.0)), end(b, view.ports.map(|p| p.1))),
            None => ("-".to_string(), "-".to_string()),
        };
        let vlan = view.vlan.map(|v| format!("vlan {v} ")).unwrap_or_default();
        let text = found.map(|f| format!(" | {} {}", f.protocol, f.text)).unwrap_or_default();
        writeln!(out, "{packets} {} {from} > {to} {} {vlan}{}{}{text}", clock(packet.time), view.name(), view.tunnels, view.describe())?;
    }
    if options.conversations && !options.quiet {
        write_conversations(&mut out, &flows, options)?;
    }
    out.flush()?;
    if options.stats {
        let seconds = start.elapsed().as_secs_f64();
        let megabytes = capture.offset() as f64 / 1e6;
        let memory = std::fs::read_to_string("/proc/self/status").ok().and_then(|s| s.lines().find(|l| l.starts_with("VmHWM")).map(|l| l[6..].trim().to_string()));
        eprintln!(
            "{packets} packets, {} conversations, {megabytes:.1} MB in {seconds:.3} s: {:.0} MB/s, {:.0} packets/s, memory at most {}",
            flows.table.len(),
            megabytes / seconds,
            packets as f64 / seconds,
            memory.as_deref().unwrap_or("unknown"),
        );
    }
    Ok(whole)
}

fn main() -> ExitCode {
    let options = match options() {
        Ok(options) => options,
        Err(e) => {
            eprintln!("{}{USAGE}", if e.is_empty() { e } else { format!("pcapstat: {e}\n") });
            return ExitCode::from(2);
        }
    };
    match run(&options) {
        Ok(true) => ExitCode::SUCCESS,
        Ok(false) => ExitCode::FAILURE,
        // `pcapstat file | head` is not an error
        Err(e) if e.downcast_ref::<std::io::Error>().is_some_and(|e| e.kind() == std::io::ErrorKind::BrokenPipe) => ExitCode::SUCCESS,
        Err(e) => {
            eprintln!("pcapstat: {e}");
            ExitCode::FAILURE
        }
    }
}
