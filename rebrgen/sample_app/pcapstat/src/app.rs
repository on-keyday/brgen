//! What is above TCP and UDP: DNS, the ClientHello of TLS, the heads of HTTP.
use crate::gen::{dns, http, link, tls, DecodeError};
use std::net::IpAddr;

/// What a conversation is, and what its packet said.
#[derive(Debug, Clone, PartialEq)]
pub struct Found {
    pub protocol: &'static str,
    pub text: String,
    /// the name of the server, for the table of conversations
    pub name: Option<String>,
}

#[derive(Debug, PartialEq)]
pub enum Parse {
    Found(Found),
    /// the start of something that needs more bytes
    More,
    Unknown,
}

/// The start of a TCP stream. `cut`: no more bytes will come, so what there is has to do.
pub fn stream(head: &[u8], ports: (u16, u16), cut: bool) -> Parse {
    if ports.0 == 53 || ports.1 == 53 {
        let mut framed = link::DnsOverTcp::default();
        let mut used = 0;
        return match framed.decode_direct(head, &mut used) {
            Ok(()) => dns(&framed.message).map_or(Parse::Unknown, Parse::Found),
            Err(e) if e.is_eof() && !cut => Parse::More,
            Err(_) => head.get(2..).and_then(dns).map_or(Parse::Unknown, Parse::Found),
        };
    }
    if head.is_empty() {
        return Parse::More;
    }
    if head[0] == u8::from(tls::ContentType::handshake) {
        return client_hello(head, cut);
    }
    http_head(head, cut)
}

/// A name of DNS in `name`, whose pointers are offsets in `message`.
fn dns_name<'m>(message: &'m [u8], name: &dns::DomainName<'m>) -> String {
    let mut text = String::new();
    let mut name = name.clone();
    // every pointer has to go to an earlier place, so this ends
    let mut limit = message.len();
    loop {
        let mut next = None;
        for label in name.labels.iter() {
            if let Some(pointer) = label.pointer() {
                next = Some(*pointer as usize);
            } else if let Some(bytes) = label.label().filter(|b| !b.is_empty()) {
                if !text.is_empty() {
                    text.push('.');
                }
                text.extend(bytes.iter().map(|&b| if b.is_ascii_graphic() { b as char } else { '?' }));
            }
        }
        match next {
            Some(at) if at < limit => {
                limit = at;
                match dns::DomainName::decode_slice_direct(&message[at..]) {
                    Ok((target, _)) => name = target,
                    Err(_) => return text + "(bad pointer)",
                }
            }
            Some(_) => return text + "(bad pointer)",
            None if text.is_empty() => return ".".to_string(),
            None => return text,
        }
    }
}

fn dns_type(code: u16) -> String {
    let name = match code {
        1 => "A",
        2 => "NS",
        5 => "CNAME",
        6 => "SOA",
        12 => "PTR",
        15 => "MX",
        16 => "TXT",
        28 => "AAAA",
        33 => "SRV",
        41 => "OPT",
        65 => "HTTPS",
        other => return format!("TYPE{other}"),
    };
    name.to_string()
}

/// A DNS message, or None if it is not one. A message that was cut gives what is before the cut.
pub fn dns(bytes: &[u8]) -> Option<Found> {
    // decode_direct and not decode_slice_direct: after an error the object keeps what was read
    let mut message = dns::DNSMessage::default();
    let cut = match message.decode_direct(bytes, &mut 0) {
        Ok(()) => false,
        Err(e) if e.is_eof() => true,
        Err(_) => return None,
    };
    let question = message.questions.first();
    if cut && question.is_none() {
        return None;
    }
    let name = question.map(|q| dns_name(bytes, &q.name));
    let kind = question.map(|q| dns_type(q.r#type)).unwrap_or_default();
    let mut text = format!("{} {kind} {}", if message.header.response() { "response" } else { "query" }, name.as_deref().unwrap_or("-"));
    if message.header.response() {
        let code = message.header.return_code();
        if code != dns::DNSReturnCode::NOERROR {
            text += match code {
                dns::DNSReturnCode::NXDOMAIN => " NXDOMAIN",
                dns::DNSReturnCode::SERVFAIL => " SERVFAIL",
                dns::DNSReturnCode::REFUSED => " REFUSED",
                _ => " error",
            };
        }
        for answer in message.answers.iter() {
            text += " ";
            text += &match (answer.r#type, &answer.data[..]) {
                (1, &[a, b, c, d]) => IpAddr::from([a, b, c, d]).to_string(),
                (28, data) if data.len() == 16 => IpAddr::from(<[u8; 16]>::try_from(data).unwrap()).to_string(),
                (2 | 5 | 12, data) => match dns::DomainName::decode_slice_direct(data) {
                    Ok((target, _)) => format!("{} {}", dns_type(answer.r#type), dns_name(bytes, &target)),
                    Err(e) => format!("bad {}: {e}", dns_type(answer.r#type)),
                },
                (code, data) => format!("{}[{}]", dns_type(code), data.len()),
            };
        }
    }
    if cut {
        text += " (cut)";
    }
    Some(Found { protocol: "dns", text, name })
}

/// The ClientHello at the start of a TLS stream. It can be in more than one record.
fn client_hello(head: &[u8], cut: bool) -> Parse {
    let mut handshake = Vec::new();
    let mut at = 0;
    loop {
        let mut record = tls::TLSRecord::default();
        let mut used = at;
        let read = record.decode_direct(head, &mut used);
        if used >= at + 5 && (record.r#type != tls::ContentType::handshake || u16::from(record.legacy_version) >> 8 != 3) {
            return Parse::Unknown;
        }
        match read {
            Ok(()) => handshake.extend_from_slice(&record.fragment),
            Err(e) if e.is_eof() && !cut => return Parse::More,
            Err(e) if e.is_eof() => handshake.extend_from_slice(head.get(at + 5..).unwrap_or_default()),
            Err(_) => return Parse::Unknown,
        }
        let Ok((header, body)) = tls::HandshakeHeader::decode_slice_direct(&handshake) else {
            if cut {
                return Parse::Unknown;
            }
            at = used;
            continue;
        };
        if header.msg_type() == tls::HandshakeType::server_hello {
            return Parse::Found(Found { protocol: "tls", text: "ServerHello".to_string(), name: None });
        }
        if header.msg_type() != tls::HandshakeType::client_hello {
            return Parse::Unknown;
        }
        let length = header.length() as usize;
        let whole = body.len() >= length;
        match describe_hello(&body[..length.min(body.len())], whole, cut) {
            Parse::More => at = used, // the next record has the rest
            parse => return parse,
        }
    }
}

/// `whole`: the body has all the bytes that the header of the handshake says, so what is missing is an error.
/// If it has not, the error of the decoder tells the two apart: a length that does not fit in the list of the
/// extensions is wrong however many bytes come, and is not waited for.
fn describe_hello(body: &[u8], whole: bool, cut: bool) -> Parse {
    let mut hello = tls::ClientHello::default();
    let mut used = 0;
    let mut extensions = Vec::new();
    let cut = match hello.decode_direct(body, &mut used) {
        Ok(()) => {
            extensions = hello.extensions.extensions.into_owned();
            false
        }
        Err(e) if e.is_eof() && !whole && !cut => return Parse::More,
        Err(e) if e.is_eof() && !whole => {
            // The extensions are in an input.subrange(length), of which nothing is read when a part is missing:
            // read those that are there one by one.
            while hello.extensions.length != 0 {
                let mut extension = tls::Extension::default();
                if extension.decode_direct(body, &mut used).is_err() {
                    break;
                }
                extensions.push(extension);
            }
            true
        }
        Err(_) => return Parse::Unknown,
    };
    let mut name = None;
    let mut alpn = Vec::new();
    for extension in &extensions {
        match extension.extension_type {
            tls::ExtensionType::server_name => {
                if let Ok((list, _)) = tls::ServerNameList::decode_slice_direct(&extension.extension_data) {
                    name = list.server_name_list.first().map(|n| String::from_utf8_lossy(&n.name.host_name).into_owned());
                }
            }
            tls::ExtensionType::application_layer_protocol_negotiation => {
                if let Ok((list, _)) = tls::ProtocolNameList::decode_slice_direct(&extension.extension_data) {
                    alpn = list.protocol_name_list.iter().map(|p| String::from_utf8_lossy(&p.name).into_owned()).collect();
                }
            }
            _ => {}
        }
    }
    let mut text = format!("ClientHello sni={}", name.as_deref().unwrap_or("-"));
    if !alpn.is_empty() {
        text += &format!(" alpn={}", alpn.join(","));
    }
    if cut {
        text += " (cut)";
    }
    Parse::Found(Found { protocol: "tls", text, name })
}

fn http_head(head: &[u8], cut: bool) -> Parse {
    const METHODS: &[&[u8]] = &[b"GET ", b"POST ", b"PUT ", b"HEAD ", b"DELETE ", b"OPTIONS ", b"PATCH ", b"CONNECT ", b"TRACE "];
    let starts = |word: &[u8]| head.starts_with(word) || word.starts_with(head);
    let text = |bytes: &[u8]| String::from_utf8_lossy(bytes).into_owned();
    if starts(b"HTTP/") {
        let mut response = http::ResponseHeader::default();
        return match response.decode_direct(head, &mut 0) {
            Err(e) if e.is_eof() && !cut => Parse::More,
            Err(_) if response.line.reason.is_empty() && response.line.status.is_empty() => Parse::Unknown,
            result => Parse::Found(Found {
                protocol: "http",
                text: format!("{} {}{}", text(&response.line.status), text(&response.line.reason), if result.is_err() { " (cut)" } else { "" }),
                name: None,
            }),
        };
    }
    if !METHODS.iter().any(|m| starts(m)) {
        return Parse::Unknown;
    }
    let mut request = http::RequestHeader::default();
    match request.decode_direct(head, &mut 0) {
        Err(e) if e.is_eof() && !cut => Parse::More,
        Err(_) if request.line.path.is_empty() => Parse::Unknown,
        result => {
            let host = request.fields.iter().find(|f| f.name.eq_ignore_ascii_case(b"host")).map(|f| text(f.value.trim_ascii_end()));
            Parse::Found(Found {
                protocol: "http",
                text: format!("{} {}{}{}", text(&request.line.method), host.as_deref().unwrap_or(""), text(&request.line.path), if result.is_err() { " (cut)" } else { "" }),
                name: host,
            })
        }
    }
}
