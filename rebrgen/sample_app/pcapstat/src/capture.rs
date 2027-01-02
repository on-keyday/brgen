//! Reads a pcap or pcapng file as a stream: one buffer, which holds only the packet that is looked at.
use crate::gen::{pcap, pcapng};
use std::fmt;
use std::io::Read;

/// A packet larger than this is taken for a broken file, not for a reason to ask for the memory.
const MAX_BLOCK: usize = 64 << 20;

pub struct Packet<'b> {
    /// nanoseconds since 1970
    pub time: u64,
    pub link: u32,
    pub data: &'b [u8],
    /// the length on the wire; data can be shorter (snaplen)
    pub wire_len: u32,
}

#[derive(Debug)]
pub enum CaptureError {
    Io(std::io::Error),
    /// The file ends inside of a record: offset of the record
    Truncated(u64),
    Bad(u64, String),
}
impl fmt::Display for CaptureError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            CaptureError::Io(e) => write!(f, "{e}"),
            CaptureError::Truncated(at) => write!(f, "the file ends inside of the record at offset {at}"),
            CaptureError::Bad(at, why) => write!(f, "bad record at offset {at}: {why}"),
        }
    }
}
impl std::error::Error for CaptureError {}
impl From<std::io::Error> for CaptureError {
    fn from(e: std::io::Error) -> Self {
        CaptureError::Io(e)
    }
}

/// The window of the file that is in memory.
struct Window<R> {
    reader: R,
    buffer: Vec<u8>,
    start: usize,
    end: usize,
    /// the offset of `start` in the file
    offset: u64,
}
impl<R: Read> Window<R> {
    /// Makes the next `size` bytes contiguous; fewer are there only at the end of the file.
    fn fill(&mut self, size: usize) -> std::io::Result<usize> {
        if self.end - self.start >= size {
            return Ok(size);
        }
        self.buffer.copy_within(self.start..self.end, 0);
        self.end -= self.start;
        self.start = 0;
        while self.end < size {
            // grows only as fast as bytes arrive: a broken length costs no memory
            if self.end == self.buffer.len() {
                self.buffer.resize(self.buffer.len() * 2, 0);
            }
            match self.reader.read(&mut self.buffer[self.end..]) {
                Ok(0) => break,
                Ok(n) => self.end += n,
                Err(e) if e.kind() == std::io::ErrorKind::Interrupted => {}
                Err(e) => return Err(e),
            }
        }
        Ok(size.min(self.end - self.start))
    }
    fn peek(&self, size: usize) -> &[u8] {
        &self.buffer[self.start..self.start + size]
    }
    fn skip(&mut self, size: usize) {
        self.start += size;
        self.offset += size as u64;
    }
}

struct Interface {
    link: u32,
    snap_len: u32,
    /// units of the timestamp in a second
    units: u64,
}

enum Kind {
    Pcap { is_little: bool, nanos: bool, link: u32 },
    PcapNg { is_little: bool, interfaces: Vec<Interface> },
}

pub struct Capture<R> {
    window: Window<R>,
    kind: Kind,
    /// blocks of pcapng that hold no packet that is read here
    pub skipped_blocks: u64,
}

fn bad(at: u64, why: impl fmt::Display) -> CaptureError {
    CaptureError::Bad(at, why.to_string())
}

impl<R: Read> Capture<R> {
    pub fn new(reader: R) -> Result<Self, CaptureError> {
        let mut window = Window { reader, buffer: vec![0; 256 << 10], start: 0, end: 0, offset: 0 };
        if window.fill(4)? < 4 {
            return Err(bad(0, "too short for a pcap or pcapng file"));
        }
        if window.peek(4) == [0x0A, 0x0D, 0x0D, 0x0A] {
            let kind = Kind::PcapNg { is_little: false, interfaces: Vec::new() };
            return Ok(Self { window, kind, skipped_blocks: 0 });
        }
        let size = window.fill(32)?;
        let mut state = pcap::PcapState::default();
        let mut header = pcap::PcapHeader::default();
        let mut used = 0;
        header.decode_impl_direct(window.peek(size), &mut used, &mut state).map_err(|e| bad(0, format!("not a pcap file: {e}")))?;
        let kind = Kind::Pcap {
            is_little: state.is_little,
            nanos: matches!(header.magic, 0xa1b23c4d | 0x4d3cb2a1),
            link: header.network & 0xffff, // the upper bits hold the length of the FCS
        };
        window.skip(used);
        Ok(Self { window, kind, skipped_blocks: 0 })
    }

    pub fn offset(&self) -> u64 {
        self.window.offset
    }

    /// The next packet, or None at the end of the file.
    pub fn next(&mut self) -> Result<Option<Packet<'_>>, CaptureError> {
        match self.kind {
            Kind::Pcap { is_little, nanos, link } => self.next_pcap(is_little, nanos, link),
            Kind::PcapNg { .. } => self.next_pcapng(),
        }
    }

    fn next_pcap(&mut self, is_little: bool, nanos: bool, link: u32) -> Result<Option<Packet<'_>>, CaptureError> {
        const HEADER: usize = 16;
        let window = &mut self.window;
        let at = window.offset;
        let have = window.fill(HEADER)?;
        if have == 0 {
            return Ok(None);
        }
        if have < HEADER {
            return Err(CaptureError::Truncated(at));
        }
        // A state of its own for each record: a PcapState<'a> that is kept would keep the borrow of the buffer.
        let mut state = pcap::PcapState { is_little, ..Default::default() };
        let mut header = pcap::PcapRecordHeader::default();
        header.decode_impl_direct(window.peek(HEADER), &mut 0, &mut state).map_err(|e| bad(at, e))?;
        let size = header.incl_len as usize;
        if size > MAX_BLOCK {
            return Err(bad(at, format!("a packet of {size} bytes")));
        }
        let (seconds, fraction, wire_len) = (header.ts_sec, header.ts_usec, header.orig_len);
        window.skip(HEADER);
        if window.fill(size)? < size {
            return Err(CaptureError::Truncated(at));
        }
        let data = window.start..window.start + size;
        window.skip(size);
        Ok(Some(Packet {
            time: seconds as u64 * 1_000_000_000 + fraction as u64 * if nanos { 1 } else { 1000 },
            link,
            data: &self.window.buffer[data],
            wire_len: wire_len.max(size as u32),
        }))
    }

    fn next_pcapng(&mut self) -> Result<Option<Packet<'_>>, CaptureError> {
        const SECTION_HEADER: u32 = 0x0A0D0D0A;
        let Kind::PcapNg { is_little, interfaces } = &mut self.kind else { unreachable!() };
        let window = &mut self.window;
        loop {
            let at = window.offset;
            let have = window.fill(12)?;
            if have == 0 {
                return Ok(None);
            }
            if have < 12 {
                return Err(CaptureError::Truncated(at));
            }
            if window.peek(4) == [0x0A, 0x0D, 0x0D, 0x0A] {
                let mut state = pcapng::SectionState::default();
                pcapng::SectionStart::default().decode_impl_direct(window.peek(12), &mut 0, &mut state).map_err(|e| bad(at, e))?;
                *is_little = state.is_little;
                interfaces.clear();
            }
            let state = || pcapng::SectionState { is_little: *is_little, ..Default::default() };
            let mut block = pcapng::BlockHeader::default();
            block.decode_impl_direct(window.peek(12), &mut 0, &mut state()).map_err(|e| bad(at, format!("block header: {e}")))?;
            let (kind, total) = (block.block_type, block.total_length as usize);
            if total > MAX_BLOCK {
                return Err(bad(at, format!("a block of {total} bytes")));
            }
            if window.fill(total)? < total {
                return Err(CaptureError::Truncated(at));
            }
            let block = window.start..window.start + total;
            window.skip(total);
            let bytes = &window.buffer[block.clone()];
            if bytes[4..8] != bytes[total - 4..] {
                return Err(bad(at, "the two lengths of the block differ"));
            }
            let body = &bytes[8..total - 4];
            let mut used = 0;
            match kind {
                1 => {
                    let mut description = pcapng::InterfaceDescription::default();
                    description.decode_impl_direct(body, &mut used, &mut state()).map_err(|e| bad(at, format!("interface: {e}")))?;
                    // if_tsresol (9): 10^-n, or 2^-n with the upper bit
                    let resolution = description.options.iter().find(|o| o.code == 9).and_then(|o| o.value.first().copied()).unwrap_or(6);
                    let units = match resolution & 0x80 {
                        0 => 10u64.checked_pow(resolution as u32),
                        _ => 1u64.checked_shl(resolution as u32 & 0x7f),
                    };
                    interfaces.push(Interface {
                        link: description.link_type as u32,
                        snap_len: description.snap_len,
                        units: units.ok_or_else(|| bad(at, "the resolution of the time is too fine"))?,
                    });
                }
                6 => {
                    let mut header = pcapng::EnhancedPacketHeader::default();
                    header.decode_impl_direct(body, &mut used, &mut state()).map_err(|e| bad(at, format!("packet: {e}")))?;
                    let interface = interfaces.get(header.interface_id as usize).ok_or_else(|| bad(at, format!("no interface {}", header.interface_id)))?;
                    let size = header.captured_length as usize;
                    if size > body.len() - used {
                        return Err(bad(at, format!("{size} bytes of packet in a block that has {}", body.len() - used)));
                    }
                    let ticks = (header.timestamp_high as u64) << 32 | header.timestamp_low as u64;
                    let from = block.start + 8 + used;
                    return Ok(Some(Packet {
                        time: (ticks as u128 * 1_000_000_000 / interface.units as u128) as u64,
                        link: interface.link,
                        wire_len: header.original_length.max(size as u32),
                        data: &self.window.buffer[from..from + size],
                    }));
                }
                3 => {
                    let mut header = pcapng::SimplePacketHeader::default();
                    header.decode_impl_direct(body, &mut used, &mut state()).map_err(|e| bad(at, format!("packet: {e}")))?;
                    let interface = interfaces.first().ok_or_else(|| bad(at, "a packet without an interface"))?;
                    let limit = if interface.snap_len == 0 { u32::MAX } else { interface.snap_len };
                    let size = (header.original_length.min(limit) as usize).min(body.len() - used);
                    let (link, wire_len, from) = (interface.link, header.original_length, block.start + 8 + used);
                    return Ok(Some(Packet { time: 0, link, wire_len, data: &self.window.buffer[from..from + size] }));
                }
                SECTION_HEADER => {}
                _ => self.skipped_blocks += 1,
            }
        }
    }
}
