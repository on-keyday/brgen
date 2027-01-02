//! The generated modules. Each has an `Error` of its own, so what the application asks of an error is a trait.

/// What the application needs to know of a failed decode.
pub trait DecodeError: std::error::Error {
    /// Whether the input ended too early (and not: whether it is wrong).
    fn is_eof(&self) -> bool;
}

macro_rules! generated {
    ($($name:ident),*) => {$(
        // The generated code keeps the names of the .bgn and has unused functions, mut and parentheses.
        #[allow(warnings)]
        pub mod $name {
            include!(concat!(env!("OUT_DIR"), "/", stringify!($name), ".rs"));
        }
        impl DecodeError for $name::Error {
            fn is_eof(&self) -> bool {
                matches!(self, $name::Error::DecodeError(_, e) if e.kind() == std::io::ErrorKind::UnexpectedEof)
            }
        }
    )*};
}

generated!(pcap, pcapng, link, ether, arp, ip, icmp, tcp, udp, gre, vxlan, geneve, mpls, dns, tls, http);
