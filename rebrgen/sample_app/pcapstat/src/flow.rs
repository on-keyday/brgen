//! Conversations, and the start of each TCP stream in order.
use crate::app::{self, Found, Parse};
use crate::packet::{Tcp, Upper, View};
use std::collections::{BTreeMap, HashMap};
use std::net::IpAddr;

/// How much of a stream is kept until it is known what it is.
const MAX_HEAD: usize = 64 << 10;
/// How many segments that came too early are kept.
const MAX_EARLY: usize = 32;

/// The smaller end first, so both directions have the same key.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct Key {
    pub protocol: &'static str,
    pub a: (IpAddr, u16),
    pub b: (IpAddr, u16),
}

#[derive(Default)]
struct Stream {
    next: Option<u32>,
    head: Vec<u8>,
    early: BTreeMap<u32, (Vec<u8>, usize)>,
    done: bool,
}

#[derive(Default, Clone, Copy)]
pub struct Count {
    pub packets: u64,
    pub bytes: u64,
}

pub struct Conversation {
    /// the end that sent the first packet is `a` of the key
    pub a_first: bool,
    /// from the first sender, and to it
    pub counts: [Count; 2],
    pub first: u64,
    pub last: u64,
    pub application: Option<&'static str>,
    pub name: Option<String>,
    streams: Option<Box<[Stream; 2]>>,
}

#[derive(Default)]
pub struct Flows {
    pub table: HashMap<Key, Conversation>,
}

impl Flows {
    /// Counts the packet. Returns the conversation, and what the packet (or the stream that it completed) said.
    pub fn add(&mut self, view: &View, time: u64, wire_len: u32) -> (Option<&Conversation>, Option<Found>) {
        let Some((source, target)) = view.addresses else { return (None, None) };
        let ports = view.ports.unwrap_or((0, 0));
        let (from, to) = ((source, ports.0), (target, ports.1));
        let forward = from <= to;
        let (a, b) = if forward { (from, to) } else { (to, from) };
        let tcp = matches!(view.upper, Upper::Tcp(_));
        let conversation = self.table.entry(Key { protocol: view.name(), a, b }).or_insert_with(|| Conversation {
            a_first: forward,
            counts: Default::default(),
            first: time,
            last: time,
            application: None,
            name: None,
            streams: tcp.then(Default::default),
        });
        let side = (forward != conversation.a_first) as usize;
        conversation.counts[side].packets += 1;
        conversation.counts[side].bytes += wire_len as u64;
        conversation.last = conversation.last.max(time);
        let found = match &view.upper {
            Upper::Udp if ports.0 == 53 || ports.1 == 53 || ports.1 == 5353 => app::dns(view.payload),
            Upper::Tcp(tcp) => conversation.streams.as_mut().and_then(|s| s[side].add(tcp, view, ports)),
            _ => None,
        };
        if conversation.streams.as_ref().is_some_and(|s| s[0].done && s[1].done) {
            conversation.streams = None; // both sides are known: only the counts are kept
        }
        if let Some(found) = &found {
            conversation.application = Some(found.protocol);
            if conversation.name.is_none() {
                conversation.name = found.name.clone();
            }
        }
        (Some(conversation), found)
    }
}

impl Stream {
    fn add(&mut self, tcp: &Tcp, view: &View, ports: (u16, u16)) -> Option<Found> {
        if self.done {
            return None;
        }
        if tcp.syn {
            self.next = Some(tcp.seq.wrapping_add(1));
            return None;
        }
        if view.payload.is_empty() {
            return None;
        }
        let next = *self.next.get_or_insert(tcp.seq); // the capture started in the middle
        let ahead = tcp.seq.wrapping_sub(next) as i32;
        if ahead > 0 {
            if self.early.len() < MAX_EARLY && (ahead as usize) < MAX_HEAD {
                self.early.insert(tcp.seq, (view.payload.to_vec(), view.missing));
            }
            return None;
        }
        let mut cut = self.append(view.payload, view.missing, ahead.unsigned_abs() as usize);
        while !cut {
            let next = self.next.unwrap();
            let Some((&seq, _)) = self.early.iter().find(|(&seq, _)| seq.wrapping_sub(next) as i32 <= 0) else { break };
            let (bytes, missing) = self.early.remove(&seq).unwrap();
            cut = self.append(&bytes, missing, next.wrapping_sub(seq) as usize);
        }
        let parse = app::stream(&self.head, ports, cut || self.head.len() >= MAX_HEAD);
        if parse == Parse::More {
            return None;
        }
        *self = Stream { done: true, ..Default::default() };
        match parse {
            Parse::Found(found) => Some(found),
            _ => None,
        }
    }

    /// Adds what is new of a segment. Returns whether bytes are missing after it: the snaplen cut them.
    fn append(&mut self, bytes: &[u8], missing: usize, known: usize) -> bool {
        if known >= bytes.len() + missing {
            return false; // a retransmission
        }
        self.head.extend_from_slice(bytes.get(known..).unwrap_or_default());
        self.next = self.next.map(|n| n.wrapping_add((bytes.len() + missing - known) as u32));
        missing > 0
    }
}
