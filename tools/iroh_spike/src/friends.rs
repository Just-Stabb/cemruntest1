//! 0213: the Friend Code service (docs/friend-codes.md).
//!
//! One long-lived endpoint per Cemu run, bound with the player's persistent secret key: its endpoint id is the player's
//! Friend Code (`code::encode_friend`). It only talks to the friends in its list:
//!
//! - **Mutual.** It dials the friends in its list, and accepts a connection only from an endpoint id in its list (anyone
//!   else is closed with `close::NOT_ADDED` right after the handshake). So a connection exists only when both players have
//!   added each other; a dialer told `NOT_ADDED` shows that friend as "pending" (they haven't added you yet) and asks again
//!   slowly.
//! - **Relay only.** The endpoint has no IP transport (`clear_ip_transports`): every packet goes through the relay (n0's
//!   public relays, or the configured one). Someone who has your code but isn't your friend can learn that you are online
//!   and which relay you use, never an IP address (iroh starts NAT traversal before an application can refuse a
//!   connection, so a direct path would leak addresses to anyone holding the code). The room's own link (the invite code's
//!   endpoint, made per room) keeps its direct path.
//! - **Presence.** Each connection carries datagrams holding this side's whole state (an opaque presence blob and an
//!   opaque profile blob that Cemu fills: the name, the greeting, the Mii, the room state), sent when it changes and every
//!   `HEARTBEAT` (a lost datagram is replaced by the next one). The library never reads the blobs.
//! - **Picture (0225).** This player's profile picture (an opaque blob Cemu fills: a 64 x 64 PNG) goes to each connected
//!   friend once per connection and again when it changes, on a QUIC unidirectional stream ("S4FI", the version 1, the length
//!   (u32, little-endian), the bytes; at most `MAX_PICTURE`; a length 0 removes it). A build before 0225 never accepts a
//!   stream: the stream is left unread there and the connection goes on as before (its datagrams unchanged).
//! - **One connection per pair.** Both may dial at once: the connection dialed by the side with the smaller endpoint id is
//!   kept, the other closed with `close::DUPLICATE`.
//!
//! - **Health (0252).** The home relay as iroh reports it (its host name, connected or not, its last error), a check of this
//!   player's own discovery record (asked of n0's pkarr server over HTTPS and of DNS, every 5 minutes: is the current home relay
//!   published, how old is the record, any sign of a wrong clock), and each friend's last dial error (its kind and iroh's own
//!   words, addresses and ids taken out) with what discovery says about that friend. Cemu logs the changes.
//! - **Dials go through n0's relays too (0252).** A Friend Code made with n0's relays names no relay (hint 0): before 0252 a dial
//!   found the friend only through discovery (n0's pkarr / DNS), so a player whose records didn't get published, or whose PC
//!   couldn't look them up, was unreachable both ways although its relay was up. Now a dial is also sent through each of n0's
//!   relays (iroh sends the handshake on every known path until one answers) and through the relay the friend was last reached
//!   on: a friend connected to any n0 relay is found without discovery.
//!
//! Nothing here logs or returns an IP address.

use std::{
    sync::{Arc, Mutex},
    time::{Duration, Instant},
};

use bytes::Bytes;
use iroh::{
    address_lookup::{
        AddrFilter, DnsAddressLookup, PkarrPublisher, PkarrRelayClient, PkarrResolver, N0_DNS_ENDPOINT_ORIGIN_PROD,
        N0_DNS_PKARR_RELAY_PROD,
    },
    endpoint::{
        presets, ConnectError, ConnectWithOptsError, ConnectingError, Connection, ConnectionError, PortmapperConfig, VarInt,
    },
    endpoint_info::EndpointInfo,
    Endpoint, EndpointAddr, PublicKey, RelayMode, RelayUrl, SecretKey, TransportAddr, Watcher,
};

use crate::{code, code_error, err, flags, n0_relay, relay_host, HINT_CUSTOM, HINT_NONE};

/// The QUIC application protocol of the friends service (its own, never a room's).
pub const ALPN: &[u8] = b"smash4-friends/1";
/// The most friends in a list.
pub const MAX_FRIENDS: usize = 100;
/// 0216: the most distinct refused endpoint ids kept for the incoming count.
pub const MAX_INCOMING: usize = 1000;
/// The largest profile / presence blob (bytes).
pub const MAX_PROFILE: usize = 512;
pub const MAX_PRESENCE: usize = 256;
/// 0225: the largest profile picture (bytes; the 64 x 64 PNG Cemu sends is at most 48 x 1100 bytes).
pub const MAX_PICTURE: usize = 64 * 1024;
const PICTURE_MAGIC: &[u8; 4] = b"S4FI";
const PICTURE_VERSION: u8 = 1;
const PICTURE_TIMEOUT: Duration = Duration::from_secs(60);
/// The state is sent again this often on every connection (and at once when it changes).
pub const HEARTBEAT: Duration = Duration::from_secs(10);
const CONNECT_TIMEOUT: Duration = Duration::from_secs(20);
/// 0252: a dial waits longer than iroh's own handshake limit (QUIC's 30 s idle timeout), so a failed dial carries iroh's own reason
const DIAL_TIMEOUT: Duration = Duration::from_secs(40);
const ONLINE_TIMEOUT: Duration = Duration::from_secs(10);
const TICK: Duration = Duration::from_millis(100);
/// 0252: this player's own discovery record is checked this long after the relay is first reached (or changes), then this often
const DISC_FIRST: Duration = Duration::from_secs(20);
const DISC_EVERY: Duration = Duration::from_secs(300);
/// 0252: a friend's discovery record is looked up after a failed dial at most this often
const DISC_FRIEND_EVERY: Duration = Duration::from_secs(300);
const DISC_TIMEOUT: Duration = Duration::from_secs(10);
/// 0252: a published record older than this (iroh republishes every 5 minutes) means the publishes aren't getting through
const DISC_STALE_S: i64 = 15 * 60;
/// 0252: a record signed further than this in the future of this PC's clock is a sign of a wrong clock
const CLOCK_SKEW_S: i64 = 120;

/// 0252: what the discovery check of this player's own record found (`Health::discovery`)
pub mod disc {
    /// not checked yet (the relay not reached yet, or the first check still to come)
    pub const UNKNOWN: i32 = 0;
    /// the current home relay is published, recently
    pub const OK: i32 = 1;
    /// n0's pkarr server has no record for this code: the publishes don't get through
    pub const NOT_FOUND: i32 = 2;
    /// n0's pkarr server couldn't be asked (blocked, no DNS, ...)
    pub const FAILED: i32 = 3;
    /// the record names another relay than the current home relay (or none)
    pub const OTHER_RELAY: i32 = 4;
    /// discovery is off (`flags::NO_DISCOVERY`, or a relay of one's own)
    pub const OFF: i32 = 5;
    /// the record is published, but this PC's DNS can't look iroh records up (friends' records included)
    pub const DNS_FAILED: i32 = 6;
    /// the record is older than DISC_STALE_S: the republishes don't get through
    pub const STALE: i32 = 7;
}

/// Application close codes on a friends connection.
pub mod close {
    /// The other side hasn't added this side's code (yet).
    pub const NOT_ADDED: u32 = 2;
    /// The other side removed this side from its list.
    pub const REMOVED: u32 = 3;
    /// A second connection between the same two players (the other one is kept).
    pub const DUPLICATE: u32 = 4;
    /// The other side's service is closing (Cemu quits).
    pub const BYE: u32 = 5;
    /// A message that isn't this protocol.
    pub const BAD: u32 = 6;
}

/// A friend's state as this side sees it.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(i32)]
pub enum FriendState {
    /// Not reached (Cemu not running there, or no route yet); asked again with a back-off.
    Offline = 0,
    /// A connection is up, its first state message not come yet.
    Connecting = 1,
    /// Reached, but they haven't added this player's code (or removed it).
    Pending = 2,
    /// Mutual friends, connected: their profile and presence are current.
    Online = 3,
}

/// The service's own state.
pub mod svc {
    pub const STARTING: i32 = 1;
    /// The relay is reached: friends can reach this player.
    pub const ONLINE: i32 = 2;
    /// Bound, but no relay reached yet (offline, or the relay blocked); it keeps trying.
    pub const NO_RELAY: i32 = 3;
    pub const CLOSED: i32 = 5;
    pub const FAILED: i32 = 6;
}

/// A friend, as `friend_info` / `s4f_friend` give it. Mirrors `S4fFriend` in the header.
#[derive(Clone, Copy)]
#[repr(C)]
pub struct FriendInfo {
    pub state: i32,
    /// The round trip on the connection (ms), -1 when not connected.
    pub rtt_ms: i32,
    /// Seconds since `state` last changed.
    pub seconds: i32,
    /// Why the last connection ended / the last dial failed (a `close::*` code, or an `err::*` code < 0; 0 none).
    pub reason: i32,
    pub profile_len: i32,
    pub presence_len: i32,
    /// Counts up whenever this friend's state, profile or presence changed.
    pub updates: u32,
    /// Connections made with this friend since the service started.
    pub connections: u32,
    /// The friend's code, NUL-terminated.
    pub code: [u8; 80],
    pub profile: [u8; MAX_PROFILE],
    pub presence: [u8; MAX_PRESENCE],
}

impl Default for FriendInfo {
    fn default() -> Self {
        FriendInfo {
            state: 0,
            rtt_ms: -1,
            seconds: 0,
            reason: 0,
            profile_len: 0,
            presence_len: 0,
            updates: 0,
            connections: 0,
            code: [0; 80],
            profile: [0; MAX_PROFILE],
            presence: [0; MAX_PRESENCE],
        }
    }
}

const _: () = assert!(std::mem::size_of::<FriendInfo>() == 32 + 80 + MAX_PROFILE + MAX_PRESENCE);

/// The service, as `status` / `s4f_status` give it. Mirrors `S4fStatus` in the header.
#[derive(Debug, Clone, Copy, Default)]
#[repr(C)]
pub struct ServiceStatus {
    /// `svc::*`
    pub state: i32,
    pub error: i32,
    pub friends: i32,
    pub online: i32,
    pub pending: i32,
    /// Connections refused because their code isn't in this list (someone who has this code, not a friend here).
    pub refused: u32,
    /// Counts up whenever anything `friend_info` gives changed.
    pub updates: u32,
    /// 0216: the players who added this code and aren't in this list (distinct endpoint ids whose connection was refused since the
    /// service started; one added to the list leaves the count). The window shows the count only (the user's choice): a
    /// stranger's profile is never accepted.
    pub incoming: u32,
}

/// 0252: the service's health, as `health` / `s4f_health` give it. Mirrors `S4fHealth` in the header. Text fields are UTF-8,
/// NUL-terminated, host names only (never an address).
#[derive(Clone, Copy)]
#[repr(C)]
pub struct Health {
    /// 1: the home relay is connected
    pub relay_connected: i32,
    /// counts the home relay's changes (another relay, connected / lost)
    pub relay_changes: u32,
    /// `disc::*`
    pub discovery: i32,
    /// > 0: this player's own record is signed this many seconds in the future of this PC's clock (a clock behind); 0: no sign
    pub clock_skew_s: i32,
    /// the relay hint in this player's own Friend Code (0 none: n0's relays, found by discovery; 5 a relay of one's own)
    pub code_hint: i32,
    /// counts the discovery checks done
    pub checks: u32,
    /// counts up when anything here changed
    pub updates: u32,
    pub _reserved: u32,
    /// the home relay's host name ("" none yet; "(an IP address)" for a relay named by address)
    pub home_relay: [u8; 96],
    /// the home relay's last connection error (iroh's words, addresses taken out; "" none)
    pub relay_error: [u8; 160],
    /// what the last discovery check found, in words
    pub discovery_detail: [u8; 240],
}

impl Default for Health {
    fn default() -> Self {
        Health {
            relay_connected: 0,
            relay_changes: 0,
            discovery: 0,
            clock_skew_s: 0,
            code_hint: 0,
            checks: 0,
            updates: 0,
            _reserved: 0,
            home_relay: [0; 96],
            relay_error: [0; 160],
            discovery_detail: [0; 240],
        }
    }
}

/// 0252: a friend's dial health, as `friend_detail` / `s4f_friend_detail` give it. Mirrors `S4fFriendDetail` in the header.
#[derive(Clone, Copy)]
#[repr(C)]
pub struct FriendDetail {
    /// the last failed dial's kind (`err::TIMEOUT`, `err::NO_ROUTE`, `err::REFUSED`, `err::TLS`, `err::CONNECT_FAILED`; 0 none)
    pub dial_reason: i32,
    /// failed dials since the service started
    pub dial_failures: u32,
    /// counts up when anything here changed
    pub updates: u32,
    pub _reserved: u32,
    /// the relay this friend was last reached on (its host name; "" not reached since the service started)
    pub relay: [u8; 96],
    /// the last failed dial in iroh's words (addresses and ids taken out)
    pub dial_error: [u8; 240],
    /// what n0's discovery says about this friend (looked up after a failed dial, at most every 5 minutes; "" not asked)
    pub discovery: [u8; 240],
}

impl Default for FriendDetail {
    fn default() -> Self {
        FriendDetail { dial_reason: 0, dial_failures: 0, updates: 0, _reserved: 0, relay: [0; 96], dial_error: [0; 240], discovery: [0; 240] }
    }
}

const _: () = assert!(std::mem::size_of::<Health>() == 32 + 96 + 160 + 240);
const _: () = assert!(std::mem::size_of::<FriendDetail>() == 16 + 96 + 240 + 240);

fn put_text(out: &mut [u8], s: &str) {
    let mut n = s.len().min(out.len() - 1);
    while n > 0 && !s.is_char_boundary(n) {
        n -= 1;
    }
    out[..n].copy_from_slice(&s.as_bytes()[..n]);
    out[n] = 0;
}

/// 0252: an error text with every address and id taken out (IPv4 / IPv6 addresses with their ports become "<address>"; long hex
/// runs and z-base-32 ids become "<id>"), on one line, at most 230 bytes. Host names stay.
pub fn scrub(text: &str) -> String {
    let t: String = text.chars().map(|c| if c.is_control() { ' ' } else { c }).collect();
    let b: Vec<char> = t.chars().collect();
    let mut out = String::new();
    let mut i = 0;
    let is_tok = |c: char| c.is_ascii_alphanumeric() || c == '.' || c == ':' || c == '[' || c == ']' || c == '%';
    while i < b.len() {
        if !is_tok(b[i]) {
            out.push(b[i]);
            i += 1;
            continue;
        }
        let start = i;
        while i < b.len() && is_tok(b[i]) {
            i += 1;
        }
        let tok: String = b[start..i].iter().collect();
        out.push_str(&scrub_token(&tok));
    }
    let mut out = out.split_whitespace().collect::<Vec<_>>().join(" ");
    if out.len() > 230 {
        let mut n = 227;
        while !out.is_char_boundary(n) {
            n -= 1;
        }
        out.truncate(n);
        out.push_str("...");
    }
    out
}

fn scrub_token(tok: &str) -> String {
    // a trailing sentence colon / dot stays outside the token
    let core = tok.trim_end_matches(|c| c == ':' || c == '.');
    let tail = &tok[core.len()..];
    if core.is_empty() {
        return tok.to_string();
    }
    if looks_like_address(core) {
        return format!("<address>{tail}");
    }
    // ids inside a token (a.b.<z32>.c, an id's hex)
    let parts: Vec<String> = core
        .split('.')
        .map(|p| {
            let hexrun = p.len() >= 10 && p.chars().all(|c| c.is_ascii_hexdigit()) && p.chars().any(|c| c.is_ascii_digit());
            let z32 = p.len() == 52 && p.chars().all(|c| c.is_ascii_lowercase() || c.is_ascii_digit());
            if hexrun || z32 { "<id>".to_string() } else { p.to_string() }
        })
        .collect();
    format!("{}{tail}", parts.join("."))
}

fn looks_like_address(t: &str) -> bool {
    let t = t.trim_start_matches('[');
    // IPv4, with or without a port
    let v4 = t.split(':').next().unwrap_or("");
    if v4.parse::<std::net::Ipv4Addr>().is_ok() {
        return true;
    }
    // IPv6 ([a:b::c]:port, a:b::c, with a zone)
    let v6 = t.split(']').next().unwrap_or("");
    let v6 = v6.split('%').next().unwrap_or("");
    if v6.contains(':') && v6.parse::<std::net::Ipv6Addr>().is_ok() {
        return true;
    }
    false
}

/// 0252: a relay's host name for the health and the logs (one named by an IP address: never its address)
fn relay_name(u: &RelayUrl) -> String {
    let h = relay_host(u);
    if h.trim_start_matches('[').trim_end_matches(']').parse::<std::net::IpAddr>().is_ok() {
        "(a relay named by its IP address)".to_string()
    } else {
        h
    }
}

/// 0256: iroh's error words with what a non-TLS answer means put first: "received corrupt message of type InvalidContentType" is a TLS
/// client reading something that isn't TLS where the server's answer should be (the Dec 28 friend's dns.iroh.link and use1-1: Chrome said
/// ERR_SSL_PROTOCOL_ERROR on the same PC, while both answer properly elsewhere)
pub fn tls_words(text: &str) -> String {
    if text.contains("InvalidContentType") || text.contains("corrupt message") || text.contains("InvalidMessage") {
        format!("the answer wasn't TLS: something on this network (a web filter, an antivirus' HTTPS scanning, a router's security \
            feature or a DNS block) answers for that name in place of the server ({text})")
    } else {
        text.to_string()
    }
}

/// 0256: how long one relay of the relay check may take to connect
const PROBE_TIMEOUT: Duration = Duration::from_secs(10);

/// 0256: one relay checked: a relay connection made as iroh makes one (iroh-relay's client: DNS, TCP, TLS, the HTTP upgrade and the
/// relay handshake) with a throwaway key (never this player's), then closed; "NAME: reached in N ms", or "NAME: NOT reached ..." with the
/// error (scrubbed, a non-TLS answer said so)
async fn probe_relay(u: RelayUrl) -> String {
    let name = relay_name(&u);
    let t0 = Instant::now();
    let mut b = iroh_relay::client::ClientBuilder::new(u, SecretKey::generate(), iroh::dns::DnsResolver::new());
    // (the roots iroh's endpoint uses by default: webpki's, built in)
    match iroh_relay::tls::CaTlsConfig::default().client_config(iroh_relay::tls::default_provider()) {
        Ok(c) => b = b.tls_client_config(c),
        Err(_) => return format!("{name}: not checked (no TLS set-up)"),
    }
    match tokio::time::timeout(PROBE_TIMEOUT, b.connect()).await {
        Ok(Ok(c)) => {
            let ms = t0.elapsed().as_millis();
            drop(c);
            format!("{name}: reached in {ms} ms")
        }
        Ok(Err(e)) => format!("{name}: NOT reached: {}", tls_words(&scrub(&format!("{e:#}")))),
        Err(_) => format!("{name}: NOT reached in {} s (no answer: blocked, or the network is down)", PROBE_TIMEOUT.as_secs()),
    }
}

/// 0256: the relay check of `urls` (concurrently), its lines kept in order (empty ones put in now, before it runs)
fn probe_relays(shared: Arc<Shared>, urls: Vec<RelayUrl>) -> impl std::future::Future<Output = ()> {
    {
        let mut g = shared.lock();
        g.relay_probes = vec![String::new(); urls.len()];
        g.probe_updates = g.probe_updates.wrapping_add(1);
    }
    run_probes(shared, urls)
}

async fn run_probes(shared: Arc<Shared>, urls: Vec<RelayUrl>) {
    let tasks: Vec<_> = urls.into_iter().map(|u| tokio::spawn(probe_relay(u))).collect();
    for (i, t) in tasks.into_iter().enumerate() {
        let line = t.await.unwrap_or_else(|_| "not checked".to_string());
        let mut g = shared.lock();
        if let Some(p) = g.relay_probes.get_mut(i) {
            *p = line;
        }
        g.probe_updates = g.probe_updates.wrapping_add(1);
    }
}

/// 0252: what a failed dial was: its kind (`err::*`) and iroh's words (scrubbed)
pub fn classify_connect_error(e: &ConnectError) -> (i32, String) {
    let text = scrub(&format!("{e:#}"));
    let code = match e {
        ConnectError::Connect { source, .. } => match source {
            ConnectWithOptsError::NoAddress { .. } => err::NO_ROUTE,
            _ => err::CONNECT_FAILED,
        },
        ConnectError::Connecting { source, .. } => match source {
            ConnectingError::ConnectionError { source, .. } => connection_error_kind(source),
            ConnectingError::HandshakeFailure { .. } => err::TLS,
            _ => err::CONNECT_FAILED,
        },
        ConnectError::Connection { source, .. } => connection_error_kind(source),
        #[allow(unreachable_patterns)]
        _ => err::CONNECT_FAILED,
    };
    (code, text)
}

fn connection_error_kind(c: &ConnectionError) -> i32 {
    match c {
        ConnectionError::TimedOut => err::TIMEOUT,
        ConnectionError::Reset => err::REFUSED,
        ConnectionError::VersionMismatch => err::TLS,
        ConnectionError::ConnectionClosed(cc) => {
            if (0x100..0x200).contains(&u64::from(cc.error_code)) {
                err::TLS
            } else {
                err::REFUSED
            }
        }
        ConnectionError::ApplicationClosed(_) => err::PEER_CLOSED,
        ConnectionError::TransportError(t) => {
            let s = format!("{t}").to_ascii_lowercase();
            if s.contains("crypto") || s.contains("tls") || s.contains("handshake") { err::TLS } else { err::CONNECT_FAILED }
        }
        _ => err::CONNECT_FAILED,
    }
}

fn ago(s: i64) -> String {
    if s < 120 {
        format!("{s} s ago")
    } else if s < 2 * 3600 {
        format!("{} min ago", s / 60)
    } else if s < 3 * 86400 {
        format!("{} h ago", s / 3600)
    } else {
        format!("{} days ago", s / 86400)
    }
}

/// 0252: this player's own record as n0's pkarr server holds it (`relays`: its relays' host names; `ts_us`: when it was signed,
/// `now_us`: this PC's clock): the `disc::*` code, the words, the clock sign (seconds the record is ahead of the clock, 0 none)
pub fn judge_own_record(home: &str, relays: &[String], ts_us: u64, now_us: u64) -> (i32, String, i32) {
    let ahead = (ts_us as i64 - now_us as i64) / 1_000_000;
    let skew = if ahead > CLOCK_SKEW_S { ahead.min(i32::MAX as i64) as i32 } else { 0 };
    let age = (-ahead).max(0);
    let named = if relays.is_empty() { "no relay".to_string() } else { relays.join(", ") };
    let (code, mut words) = if relays.is_empty() {
        (disc::OTHER_RELAY, format!("your discovery record at dns.iroh.link names no relay (signed {}): friends' discovery can't find you", ago(age)))
    } else if !home.is_empty() && !relays.iter().any(|r| r == home) {
        (
            disc::OTHER_RELAY,
            format!("your discovery record at dns.iroh.link names {named} (signed {}), not your relay {home}: friends' discovery sends them to the old one", ago(age)),
        )
    } else if age > DISC_STALE_S {
        (
            disc::STALE,
            format!("your discovery record at dns.iroh.link is old (signed {}; it is renewed every 5 min): this PC's publishes aren't getting through", ago(age)),
        )
    } else {
        (disc::OK, format!("your relay ({named}) is published at dns.iroh.link (signed {})", ago(age)))
    };
    if skew > 0 {
        words += &format!("; the record is signed {skew} s ahead of this PC's clock (this PC's clock is behind?): a record signed earlier is refused");
    }
    (code, words, skew)
}

/// 0252: a friend's record as n0's pkarr server holds it, in words (`ts_us` its signing time, `now_us` this PC's clock)
pub fn judge_friend_record(relays: &[String], ts_us: u64, now_us: u64) -> String {
    let ahead = (ts_us as i64 - now_us as i64) / 1_000_000;
    let mut w = if relays.is_empty() {
        format!("dns.iroh.link has a record for them with no relay (signed {})", ago((-ahead).max(0)))
    } else {
        format!("dns.iroh.link has them at {} (signed {})", relays.join(", "), ago((-ahead).max(0)))
    };
    if ahead > CLOCK_SKEW_S {
        w += &format!("; their record is signed {ahead} s ahead of this PC's clock (a clock is wrong on one of the PCs)");
    } else if -ahead > DISC_STALE_S {
        w += " (old: their Cemu isn't running, or their publishes aren't getting through)";
    }
    w
}

fn now_us() -> u64 {
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_micros() as u64).unwrap_or(0)
}

fn pkarr_client(ep: &Endpoint) -> Option<PkarrRelayClient> {
    let dns = ep.dns_resolver().ok()?.clone();
    Some(PkarrRelayClient::new(N0_DNS_PKARR_RELAY_PROD.parse().ok()?, ep.tls_config().clone(), dns))
}

fn record_relays(info: &EndpointInfo) -> Vec<String> {
    let mut v: Vec<String> = info.relay_urls().map(relay_name).collect();
    v.sort();
    v.dedup();
    v
}

/// A secret key's Friend Code. `custom_relay`: the code names the configured relay (both players must configure the same
/// one); else no relay is named and friends find this player through n0's discovery (its relay only, never an address).
pub fn code_for_secret(secret: &[u8; 32], custom_relay: bool) -> String {
    let id = SecretKey::from_bytes(secret).public();
    code::encode_friend(if custom_relay { HINT_CUSTOM } else { HINT_NONE }, id.as_bytes())
}

/// Checks a Friend Code without any network (OK, or a code error).
pub fn check_friend_code(text: &str) -> i32 {
    match code::decode_friend(text) {
        Ok((_, id)) if PublicKey::from_bytes(&id).is_ok() => err::OK,
        Ok(_) => err::CODE_CHECKSUM,
        Err(e) => code_error(e),
    }
}

/// A new random secret key (32 bytes) for a player who has none yet.
pub fn new_secret() -> [u8; 32] {
    SecretKey::generate().to_bytes()
}

struct Friend {
    id: [u8; 32],
    hint: u8,
    code: String,
    state: FriendState,
    since: Instant,
    reason: i32,
    conn: Option<(u64, Connection)>,
    profile: Vec<u8>,
    presence: Vec<u8>,
    next_dial: Instant,
    backoff_ms: u64,
    dialing: bool,
    updates: u32,
    connections: u32,
    sent_seq: u32,
    sent_at: Option<Instant>,
    /// 0225: the friend's picture (empty: none), the count of pictures taken, this side's picture's seq sent on this connection
    picture: Vec<u8>,
    picture_updates: u32,
    picture_sent: u32,
    /// 0256: the friend's last note (`send_note`: e.g. a room's join-back request) and the count of notes taken from them
    note: Vec<u8>,
    note_updates: u32,
    /// 0252: the relay this friend was last reached on (dialed through too), the last dial's failure, discovery's word on them
    last_relay: Option<RelayUrl>,
    dial_reason: i32,
    dial_error: String,
    dial_failures: u32,
    disc: String,
    disc_at: Option<Instant>,
    disc_busy: bool,
    detail_updates: u32,
}

impl Friend {
    fn set_state(&mut self, s: FriendState, reason: i32) {
        if self.state != s {
            self.state = s;
            self.since = Instant::now();
        }
        self.reason = reason;
        self.updates = self.updates.wrapping_add(1);
    }
}

struct Inner {
    state: i32,
    error: i32,
    endpoint: Option<Endpoint>,
    my_id: [u8; 32],
    friends: Vec<Friend>,
    profile: Vec<u8>,
    presence: Vec<u8>,
    seq: u32,
    /// 0225: this side's picture and its seq (0: never set: nothing sent)
    picture: Vec<u8>,
    picture_seq: u32,
    refused: u32,
    /// 0216: the endpoint ids refused (distinct, at most MAX_INCOMING; `status` counts those not in the list)
    incoming: Vec<[u8; 32]>,
    updates: u32,
    next_token: u64,
    retry_min_ms: u64,
    retry_max_ms: u64,
    pending_ms: u64,
    closing: bool,
    /// 0252: the relays every dial also goes through (n0's four with n0's relays; none with a relay of one's own)
    dial_relays: Vec<RelayUrl>,
    health: HealthState,
    /// 0256: the relay check (each of n0's relays reached from here or not, and why: a player homed far away because the near relays
    /// fail, as the Dec 28 friend on n0's EU relay from North America); one line a relay, "" not done yet
    relay_probes: Vec<String>,
    probe_updates: u32,
}

/// 0252
#[derive(Default)]
struct HealthState {
    home: String,
    connected: bool,
    relay_error: String,
    relay_changes: u32,
    discovery: i32,
    discovery_detail: String,
    clock_skew_s: i32,
    checks: u32,
    updates: u32,
}

struct Shared {
    inner: Mutex<Inner>,
}

impl Shared {
    fn lock(&self) -> std::sync::MutexGuard<'_, Inner> {
        self.inner.lock().unwrap_or_else(|p| p.into_inner())
    }
}

#[derive(Clone)]
struct Config {
    relay: Option<RelayUrl>,
    flags: u32,
}

/// The friends service: a runtime (two worker threads) and one endpoint with the persistent key.
pub struct Friends {
    rt: Option<tokio::runtime::Runtime>,
    cfg: Config,
    shared: Arc<Shared>,
}

fn varint(c: u32) -> VarInt {
    VarInt::from_u32(c)
}

/// The state datagram: "S4F", version 1, kind 1, seq (LE), presence (u16 LE length + bytes), profile (the same).
fn encode_state(seq: u32, presence: &[u8], profile: &[u8]) -> Bytes {
    let mut d = Vec::with_capacity(13 + presence.len() + profile.len());
    d.extend_from_slice(b"S4F");
    d.push(1);
    d.push(1);
    d.extend_from_slice(&seq.to_le_bytes());
    d.extend_from_slice(&(presence.len() as u16).to_le_bytes());
    d.extend_from_slice(presence);
    d.extend_from_slice(&(profile.len() as u16).to_le_bytes());
    d.extend_from_slice(profile);
    Bytes::from(d)
}

fn decode_state(d: &[u8]) -> Option<(u32, Vec<u8>, Vec<u8>)> {
    if d.len() < 13 || &d[..3] != b"S4F" || d[3] != 1 || d[4] != 1 {
        return None;
    }
    let seq = u32::from_le_bytes([d[5], d[6], d[7], d[8]]);
    let pl = u16::from_le_bytes([d[9], d[10]]) as usize;
    if pl > MAX_PRESENCE || d.len() < 11 + pl + 2 {
        return None;
    }
    let presence = d[11..11 + pl].to_vec();
    let o = 11 + pl;
    let fl = u16::from_le_bytes([d[o], d[o + 1]]) as usize;
    if fl > MAX_PROFILE || d.len() != o + 2 + fl {
        return None;
    }
    Some((seq, presence, d[o + 2..].to_vec()))
}

/// 0225: a picture stream's bytes: "S4FI", the version, the length (u32, little-endian), the picture
fn encode_picture(p: &[u8]) -> Bytes {
    let mut b = Vec::with_capacity(9 + p.len());
    b.extend_from_slice(PICTURE_MAGIC);
    b.push(PICTURE_VERSION);
    b.extend_from_slice(&(p.len() as u32).to_le_bytes());
    b.extend_from_slice(p);
    Bytes::from(b)
}

fn decode_picture(d: &[u8]) -> Option<Vec<u8>> {
    if d.len() < 9 || &d[..4] != PICTURE_MAGIC || d[4] != PICTURE_VERSION {
        return None;
    }
    let n = u32::from_le_bytes([d[5], d[6], d[7], d[8]]) as usize;
    if n > MAX_PICTURE || d.len() != 9 + n {
        return None;
    }
    Some(d[9..].to_vec())
}

/// 0256: the largest note (`Friends::send_note`)
pub const MAX_NOTE: usize = 512;
const NOTE_MAGIC: &[u8; 4] = b"S4FN";
const NOTE_VERSION: u8 = 1;

/// 0256: a note stream's bytes: "S4FN", the version, the length (u16, little-endian), the note. A build before 0256 reads it as a
/// picture that doesn't decode and drops it (the connection kept)
fn encode_note(n: &[u8]) -> Bytes {
    let mut v = Vec::with_capacity(7 + n.len());
    v.extend_from_slice(NOTE_MAGIC);
    v.push(NOTE_VERSION);
    v.extend_from_slice(&(n.len() as u16).to_le_bytes());
    v.extend_from_slice(n);
    v.into()
}

fn decode_note(d: &[u8]) -> Option<Vec<u8>> {
    if d.len() < 7 || &d[..4] != NOTE_MAGIC || d[4] != NOTE_VERSION {
        return None;
    }
    let n = u16::from_le_bytes([d[5], d[6]]) as usize;
    if n > MAX_NOTE || d.len() != 7 + n {
        return None;
    }
    Some(d[7..].to_vec())
}

/// 0225: this side's picture to a friend on a new unidirectional stream (a build before 0225 never reads it: harmless)
async fn send_picture(c: Connection, p: Bytes) {
    let _ = tokio::time::timeout(PICTURE_TIMEOUT, async move {
        let mut s = c.open_uni().await.ok()?;
        s.write_all(&p).await.ok()?;
        s.finish().ok()?;
        Some(())
    })
    .await;
}

impl Friends {
    /// Starts the service with this secret key (`new_secret`'s, kept by the caller). `relay`: `None` for n0's public relays
    /// and discovery; a URL for a relay of one's own (every friend must use the same one). Returns at once; watch `status`.
    pub fn new(secret: &[u8; 32], relay: Option<&str>, flags_: u32) -> Result<Friends, i32> {
        let relay = match relay {
            Some(s) if !s.trim().is_empty() => Some(s.trim().parse::<RelayUrl>().map_err(|_| err::INVALID_ARG)?),
            _ => None,
        };
        let rt = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .thread_name("smash4-friends")
            .enable_all()
            .build()
            .map_err(|_| err::RUNTIME)?;
        let key = SecretKey::from_bytes(secret);
        let my_id = *key.public().as_bytes();
        let shared = Arc::new(Shared {
            inner: Mutex::new(Inner {
                state: svc::STARTING,
                error: 0,
                endpoint: None,
                my_id,
                friends: Vec::new(),
                profile: Vec::new(),
                presence: Vec::new(),
                seq: 1,
                picture: Vec::new(),
                picture_seq: 0,
                refused: 0,
                incoming: Vec::new(),
                updates: 0,
                next_token: 1,
                retry_min_ms: 5_000,
                retry_max_ms: 60_000,
                pending_ms: 60_000,
                closing: false,
                dial_relays: if relay.is_none() { (1..=4).filter_map(n0_relay).collect() } else { Vec::new() },
                relay_probes: Vec::new(),
                probe_updates: 0,
                health: HealthState {
                    discovery: if relay.is_some() || flags_ & flags::NO_DISCOVERY != 0 { disc::OFF } else { disc::UNKNOWN },
                    discovery_detail: if relay.is_some() || flags_ & flags::NO_DISCOVERY != 0 {
                        "discovery is off (a relay of one's own, or the tests)".to_string()
                    } else {
                        "not checked yet".to_string()
                    },
                    ..HealthState::default()
                },
            }),
        });
        let f = Friends { rt: Some(rt), cfg: Config { relay, flags: flags_ }, shared };
        f.rt().spawn(run_service(f.shared.clone(), f.cfg.clone(), key));
        Ok(f)
    }

    fn rt(&self) -> &tokio::runtime::Runtime {
        self.rt.as_ref().expect("runtime")
    }

    /// This player's Friend Code.
    pub fn my_code(&self) -> String {
        let id = self.shared.lock().my_id;
        code::encode_friend(if self.cfg.relay.is_some() { HINT_CUSTOM } else { HINT_NONE }, &id)
    }

    /// Adds a friend's code (dialed at once). OK, or a code error, OWN_CODE, LIST_FULL, RELAY_MISMATCH. Adding a code
    /// already in the list is OK (nothing changes).
    pub fn add(&self, code_text: &str) -> i32 {
        let (hint, id) = match code::decode_friend(code_text) {
            Ok(v) => v,
            Err(e) => return code_error(e),
        };
        if PublicKey::from_bytes(&id).is_err() {
            return err::CODE_CHECKSUM;
        }
        if hint == HINT_CUSTOM && self.cfg.relay.is_none() {
            return err::RELAY_MISMATCH;
        }
        let mut g = self.shared.lock();
        if id == g.my_id {
            return err::OWN_CODE;
        }
        if g.friends.iter().any(|f| f.id == id) {
            return err::OK;
        }
        if g.friends.len() >= MAX_FRIENDS {
            return err::LIST_FULL;
        }
        let now = Instant::now();
        g.friends.push(Friend {
            id,
            hint,
            code: code::encode_friend(hint, &id),
            state: FriendState::Offline,
            since: now,
            reason: 0,
            conn: None,
            profile: Vec::new(),
            presence: Vec::new(),
            next_dial: now,
            backoff_ms: 0,
            dialing: false,
            updates: 0,
            connections: 0,
            sent_seq: 0,
            sent_at: None,
            picture: Vec::new(),
            picture_updates: 0,
            picture_sent: 0,
            note: Vec::new(),
            note_updates: 0,
            last_relay: None,
            dial_reason: 0,
            dial_error: String::new(),
            dial_failures: 0,
            disc: String::new(),
            disc_at: None,
            disc_busy: false,
            detail_updates: 0,
        });
        g.updates = g.updates.wrapping_add(1);
        err::OK
    }

    /// Removes a friend: a connection with them is closed with `close::REMOVED` (they see this player as pending), and
    /// their next connection is refused. OK, or INVALID_ARG when the code isn't in the list.
    pub fn remove(&self, code_text: &str) -> i32 {
        let id = match code::decode_friend(code_text) {
            Ok((_, id)) => id,
            Err(e) => return code_error(e),
        };
        let conn = {
            let mut g = self.shared.lock();
            let Some(i) = g.friends.iter().position(|f| f.id == id) else { return err::INVALID_ARG };
            let f = g.friends.remove(i);
            g.updates = g.updates.wrapping_add(1);
            f.conn
        };
        if let Some((_, c)) = conn {
            c.close(varint(close::REMOVED), b"removed");
        }
        err::OK
    }

    /// This player's profile blob (sent to every connected friend; at most MAX_PROFILE bytes).
    pub fn set_profile(&self, data: &[u8]) -> i32 {
        if data.len() > MAX_PROFILE {
            return err::TOO_BIG;
        }
        let mut g = self.shared.lock();
        if g.profile != data {
            g.profile = data.to_vec();
            g.seq = g.seq.wrapping_add(1);
        }
        err::OK
    }

    /// This player's presence blob (at most MAX_PRESENCE bytes).
    pub fn set_presence(&self, data: &[u8]) -> i32 {
        if data.len() > MAX_PRESENCE {
            return err::TOO_BIG;
        }
        let mut g = self.shared.lock();
        if g.presence != data {
            g.presence = data.to_vec();
            g.seq = g.seq.wrapping_add(1);
        }
        err::OK
    }

    /// 0225: this player's profile picture (an opaque blob, at most MAX_PICTURE bytes; empty: none). Each connected friend gets
    /// it on a stream now, and every friend connected later at its connection.
    pub fn set_picture(&self, data: &[u8]) -> i32 {
        if data.len() > MAX_PICTURE {
            return err::TOO_BIG;
        }
        let mut g = self.shared.lock();
        if g.picture != data || g.picture_seq == 0 {
            g.picture = data.to_vec();
            g.picture_seq = g.picture_seq.wrapping_add(1).max(1);
        }
        err::OK
    }

    /// 0225: friend `i`'s picture into `out` (its length, which may be more than `out` holds: then nothing is copied) and the
    /// count of pictures taken from them (changes when the picture does).
    pub fn friend_picture(&self, i: i32, out: &mut [u8]) -> Result<(usize, u32), i32> {
        let g = self.shared.lock();
        if i < 0 || i as usize >= g.friends.len() {
            return Err(err::INVALID_ARG);
        }
        let f = &g.friends[i as usize];
        if f.picture.len() <= out.len() {
            out[..f.picture.len()].copy_from_slice(&f.picture);
        }
        Ok((f.picture.len(), f.picture_updates))
    }

    /// 0256: the relay check again, of these relays (the tests; n0's four are checked at the start by themselves)
    pub fn probe_relays(&self, urls: &[&str]) -> i32 {
        let mut v = Vec::new();
        for u in urls {
            match u.trim().parse::<RelayUrl>() {
                Ok(r) => v.push(r),
                Err(_) => return err::INVALID_ARG,
            }
        }
        let Some(rt) = self.rt.as_ref() else { return err::RUNTIME };
        rt.spawn(probe_relays(self.shared.clone(), v));
        err::OK
    }

    /// 0256: the relay check's line `i` ("" not done yet) and the count of its changes; INVALID_ARG past the last
    pub fn relay_probe(&self, i: i32) -> Result<(String, u32), i32> {
        let g = self.shared.lock();
        match usize::try_from(i).ok().and_then(|i| g.relay_probes.get(i)) {
            Some(l) => Ok((l.clone(), g.probe_updates)),
            None => Err(err::INVALID_ARG),
        }
    }

    /// 0256: a short note (at most MAX_NOTE bytes, opaque: Cemu's) to friend `i` on its connection, now, once (its own stream; a
    /// build before 0256 drops it). NOT_CONNECTED when the friend isn't online. The friend reads the last one with `friend_note`.
    pub fn send_note(&self, i: i32, data: &[u8]) -> i32 {
        if data.len() > MAX_NOTE {
            return err::TOO_BIG;
        }
        let conn = {
            let g = self.shared.lock();
            if i < 0 || i as usize >= g.friends.len() {
                return err::INVALID_ARG;
            }
            let f = &g.friends[i as usize];
            match (&f.conn, f.state) {
                (Some((_, c)), FriendState::Online) => c.clone(),
                _ => return err::NOT_CONNECTED,
            }
        };
        let Some(rt) = self.rt.as_ref() else { return err::RUNTIME };
        rt.spawn(send_picture(conn, encode_note(data)));   // (the same one-stream send as a picture's)
        err::OK
    }

    /// 0256: friend `i`'s last note into `out` (its length, which may be more than `out` holds: then nothing is copied) and the count
    /// of notes taken from them (changes with each note, the same bytes again too).
    pub fn friend_note(&self, i: i32, out: &mut [u8]) -> Result<(usize, u32), i32> {
        let g = self.shared.lock();
        if i < 0 || i as usize >= g.friends.len() {
            return Err(err::INVALID_ARG);
        }
        let f = &g.friends[i as usize];
        if f.note.len() <= out.len() {
            out[..f.note.len()].copy_from_slice(&f.note);
        }
        Ok((f.note.len(), f.note_updates))
    }

    /// The retry delays (ms): an unreachable friend is dialed again after `min`, doubling up to `max`; a pending one
    /// (hasn't added this code) every `pending`. Defaults 5 s / 60 s / 60 s (the tests shorten them).
    pub fn set_retry(&self, min_ms: u32, max_ms: u32, pending_ms: u32) -> i32 {
        if min_ms == 0 || max_ms < min_ms || pending_ms == 0 {
            return err::INVALID_ARG;
        }
        let mut g = self.shared.lock();
        g.retry_min_ms = min_ms as u64;
        g.retry_max_ms = max_ms as u64;
        g.pending_ms = pending_ms as u64;
        err::OK
    }

    /// 0252: the relays every dial also goes through (replacing the default: n0's four relays with n0's relays, none with a
    /// relay of one's own). OK, or INVALID_ARG for a URL that doesn't parse (nothing changed then).
    pub fn set_dial_relays(&self, urls: &[&str]) -> i32 {
        let mut v = Vec::new();
        for u in urls {
            match u.trim().parse::<RelayUrl>() {
                Ok(r) => v.push(r),
                Err(_) => return err::INVALID_ARG,
            }
        }
        self.shared.lock().dial_relays = v;
        err::OK
    }

    /// 0252: the service's health (the home relay, the discovery check, the clock sign)
    pub fn health(&self) -> Health {
        let g = self.shared.lock();
        let h = &g.health;
        let mut out = Health {
            relay_connected: h.connected as i32,
            relay_changes: h.relay_changes,
            discovery: h.discovery,
            clock_skew_s: h.clock_skew_s,
            code_hint: if self.cfg.relay.is_some() { HINT_CUSTOM as i32 } else { HINT_NONE as i32 },
            checks: h.checks,
            updates: h.updates,
            ..Health::default()
        };
        put_text(&mut out.home_relay, &h.home);
        put_text(&mut out.relay_error, &h.relay_error);
        put_text(&mut out.discovery_detail, &h.discovery_detail);
        out
    }

    /// 0252: friend `i`'s dial health
    pub fn friend_detail(&self, i: i32) -> Result<FriendDetail, i32> {
        let g = self.shared.lock();
        if i < 0 || i as usize >= g.friends.len() {
            return Err(err::INVALID_ARG);
        }
        let f = &g.friends[i as usize];
        let mut out = FriendDetail {
            dial_reason: f.dial_reason,
            dial_failures: f.dial_failures,
            updates: f.detail_updates,
            ..FriendDetail::default()
        };
        put_text(&mut out.relay, &f.last_relay.as_ref().map(relay_name).unwrap_or_default());
        put_text(&mut out.dial_error, &f.dial_error);
        put_text(&mut out.discovery, &f.disc);
        Ok(out)
    }

    pub fn status(&self) -> ServiceStatus {
        let g = self.shared.lock();
        ServiceStatus {
            state: g.state,
            error: g.error,
            friends: g.friends.len() as i32,
            online: g.friends.iter().filter(|f| f.state == FriendState::Online).count() as i32,
            pending: g.friends.iter().filter(|f| f.state == FriendState::Pending).count() as i32,
            refused: g.refused,
            updates: g.updates.wrapping_add(g.friends.iter().fold(0u32, |a, f| a.wrapping_add(f.updates))),
            incoming: g.incoming.iter().filter(|id| !g.friends.iter().any(|f| f.id == **id)).count() as u32,
        }
    }

    pub fn friend_count(&self) -> i32 {
        self.shared.lock().friends.len() as i32
    }

    /// Friend `i` (0 .. friend_count - 1, in the order added).
    pub fn friend_info(&self, i: i32) -> Result<FriendInfo, i32> {
        let g = self.shared.lock();
        if i < 0 || i as usize >= g.friends.len() {
            return Err(err::INVALID_ARG);
        }
        let f = &g.friends[i as usize];
        let mut out = FriendInfo {
            state: f.state as i32,
            seconds: f.since.elapsed().as_secs().min(i32::MAX as u64) as i32,
            reason: f.reason,
            profile_len: f.profile.len() as i32,
            presence_len: f.presence.len() as i32,
            updates: f.updates,
            connections: f.connections,
            ..FriendInfo::default()
        };
        if let Some((_, c)) = &f.conn {
            out.rtt_ms = c.paths().iter().find(|p| p.is_selected()).map(|p| p.rtt().as_millis().min(i32::MAX as u128) as i32).unwrap_or(-1);
        }
        let n = f.code.len().min(79);
        out.code[..n].copy_from_slice(&f.code.as_bytes()[..n]);
        out.profile[..f.profile.len()].copy_from_slice(&f.profile);
        out.presence[..f.presence.len()].copy_from_slice(&f.presence);
        Ok(out)
    }

    /// Closes every connection (friends see this player go offline at once) and the endpoint. Blocks for at most about
    /// half a second.
    pub fn close(mut self) {
        let (ep, conns) = {
            let mut g = self.shared.lock();
            g.closing = true;
            g.state = svc::CLOSED;
            let conns: Vec<Connection> = g.friends.iter_mut().filter_map(|f| f.conn.take().map(|(_, c)| c)).collect();
            (g.endpoint.take(), conns)
        };
        for c in conns {
            c.close(varint(close::BYE), b"bye");
        }
        if let Some(rt) = self.rt.take() {
            if let Some(ep) = ep {
                let _ = rt.block_on(async { tokio::time::timeout(Duration::from_millis(400), ep.close()).await });
            }
            rt.shutdown_timeout(Duration::from_millis(100));
        }
    }
}

impl Drop for Friends {
    fn drop(&mut self) {
        if let Some(rt) = self.rt.take() {
            rt.shutdown_background();
        }
    }
}

async fn bind(cfg: &Config, key: SecretKey) -> Result<Endpoint, i32> {
    let mut b = Endpoint::builder(presets::Minimal).secret_key(key);
    b = b.relay_mode(match &cfg.relay {
        Some(u) => RelayMode::custom([u.clone()]),
        None => RelayMode::Default,
    });
    // relay only, always (the module's comment: no address of this player ever reaches someone who only has the code)
    b = b.clear_ip_transports();
    b = b.portmapper_config(PortmapperConfig::Disabled);
    if cfg.flags & flags::NO_DISCOVERY == 0 {
        b = b.addr_filter(AddrFilter::relay_only());
        b = b
            .address_lookup(PkarrPublisher::n0_dns())
            .address_lookup(PkarrResolver::n0_dns())
            .address_lookup(DnsAddressLookup::n0_dns());
    }
    b = b.alpns(vec![ALPN.to_vec()]);
    b.bind().await.map_err(|_| err::BIND_FAILED)
}

async fn run_service(shared: Arc<Shared>, cfg: Config, key: SecretKey) {
    let ep = match bind(&cfg, key).await {
        Ok(ep) => ep,
        Err(e) => {
            let mut g = shared.lock();
            g.state = svc::FAILED;
            g.error = e;
            return;
        }
    };
    {
        let closing = {
            let mut g = shared.lock();
            if !g.closing {
                g.endpoint = Some(ep.clone());
            }
            g.closing
        };
        if closing {
            ep.close().await;
            return;
        }
    }
    // the relay: ONLINE once reached; NO_RELAY meanwhile (iroh keeps trying by itself)
    {
        let (s, e) = (shared.clone(), ep.clone());
        tokio::spawn(async move {
            if tokio::time::timeout(ONLINE_TIMEOUT, e.online()).await.is_err() {
                {
                    let mut g = s.lock();
                    if g.state == svc::STARTING {
                        g.state = svc::NO_RELAY;
                    }
                }
                e.online().await;
            }
            let mut g = s.lock();
            if !g.closing {
                g.state = svc::ONLINE;
                g.updates = g.updates.wrapping_add(1);
            }
        });
    }
    // 0252: the home relay as iroh reports it (which one, connected or lost, its last error): the health, and the service's state
    // (ONLINE while connected, NO_RELAY once lost)
    {
        let (s, e) = (shared.clone(), ep.clone());
        tokio::spawn(async move {
            let mut w = e.home_relay_status();
            loop {
                let list = w.get();
                let pick = list.iter().find(|r| r.is_connected()).or(list.first());
                let (host, connected, error) = match pick {
                    Some(r) => (
                        relay_name(r.url()),
                        r.is_connected(),
                        r.last_error().map(|x| scrub(&format!("{x:#}"))).unwrap_or_default(),
                    ),
                    None => (String::new(), false, String::new()),
                };
                note_relay(&s, host, connected, error);
                if w.updated().await.is_err() {
                    break;
                }
            }
        });
    }
    // 0256: the relay check: each of n0's four relays, once at the start (a throwaway endpoint each: never this player's key)
    if cfg.relay.is_none() && cfg.flags & flags::NO_DISCOVERY == 0 {
        tokio::spawn(probe_relays(shared.clone(), (1..=4).filter_map(n0_relay).collect()));
    }
    // 0252: this player's own discovery record checked (n0's pkarr server over HTTPS, and DNS): published, current, how old
    if cfg.relay.is_none() && cfg.flags & flags::NO_DISCOVERY == 0 {
        tokio::spawn(check_discovery(shared.clone(), ep.clone()));
    }
    // incoming: friends in the list only
    {
        let (s, e) = (shared.clone(), ep.clone());
        tokio::spawn(async move {
            while let Some(incoming) = e.accept().await {
                let s2 = s.clone();
                tokio::spawn(async move {
                    let Ok(Ok(conn)) = tokio::time::timeout(CONNECT_TIMEOUT, std::future::IntoFuture::into_future(incoming)).await else {
                        return;
                    };
                    if conn.alpn() != ALPN {
                        conn.close(varint(close::BAD), b"wrong protocol");
                        return;
                    }
                    install(s2, conn, false);
                });
            }
        });
    }
    // the scheduler: dials the friends due, sends the state where it changed or the heartbeat is due
    let mut tick = tokio::time::interval(TICK);
    loop {
        tick.tick().await;
        let mut dials: Vec<([u8; 32], u8)> = Vec::new();
        let mut sends: Vec<(Connection, Bytes)> = Vec::new();
        let mut pictures: Vec<(Connection, Bytes)> = Vec::new();
        {
            let mut g = shared.lock();
            if g.closing {
                break;
            }
            let now = Instant::now();
            let (seq, state) = (g.seq, encode_state(g.seq, &g.presence, &g.profile));
            let (pseq, picture) = (g.picture_seq, if g.picture_seq != 0 { Some(encode_picture(&g.picture)) } else { None });
            for f in g.friends.iter_mut() {
                match &f.conn {
                    Some((_, c)) => {
                        if let Some(p) = &picture {
                            if f.picture_sent != pseq && f.state == FriendState::Online {
                                f.picture_sent = pseq;
                                pictures.push((c.clone(), p.clone()));
                            }
                        }
                        if f.sent_seq != seq || f.sent_at.map(|t| now.duration_since(t) >= HEARTBEAT).unwrap_or(true) {
                            f.sent_seq = seq;
                            f.sent_at = Some(now);
                            sends.push((c.clone(), state.clone()));
                        }
                    }
                    None => {
                        if !f.dialing && now >= f.next_dial {
                            f.dialing = true;
                            dials.push((f.id, f.hint));
                        }
                    }
                }
            }
        }
        for (c, d) in sends {
            let _ = c.send_datagram(d);
        }
        for (c, p) in pictures {
            tokio::spawn(send_picture(c, p));
        }
        for (id, hint) in dials {
            tokio::spawn(dial(shared.clone(), cfg.clone(), ep.clone(), id, hint));
        }
    }
}

/// 0252: the home relay noted (the health; the service's state follows it: ONLINE while connected, NO_RELAY once lost)
fn note_relay(shared: &Shared, host: String, connected: bool, error: String) {
    let mut g = shared.lock();
    if g.closing {
        return;
    }
    let h = &mut g.health;
    let changed = h.home != host || h.connected != connected;
    if changed {
        h.relay_changes = h.relay_changes.wrapping_add(1);
    }
    if changed || h.relay_error != error {
        h.home = host;
        h.connected = connected;
        h.relay_error = error;
        h.updates = h.updates.wrapping_add(1);
    }
    let before = g.state;
    if connected {
        g.state = svc::ONLINE;
    } else if g.state == svc::ONLINE {
        g.state = svc::NO_RELAY;
    }
    if g.state != before {
        g.updates = g.updates.wrapping_add(1);
    }
}

/// 0252: this player's own record at n0's pkarr server (and through DNS), DISC_FIRST after the relay is reached or changes, then
/// every DISC_EVERY: the current home relay published? how old? signed ahead of this PC's clock?
async fn check_discovery(shared: Arc<Shared>, ep: Endpoint) {
    let Some(client) = pkarr_client(&ep) else { return };
    let me = ep.id();
    let mut seen_changes = u32::MAX;
    let mut next = Instant::now() + DISC_FIRST;
    loop {
        tokio::time::sleep(Duration::from_secs(1)).await;
        let (closing, connected, changes, home) = {
            let g = shared.lock();
            (g.closing, g.health.connected, g.health.relay_changes, g.health.home.clone())
        };
        if closing {
            return;
        }
        if !connected {
            continue;
        }
        if changes != seen_changes {
            seen_changes = changes;
            next = next.min(Instant::now() + DISC_FIRST);
        }
        if Instant::now() < next {
            continue;
        }
        next = Instant::now() + DISC_EVERY;
        let (mut code, mut words, skew) = match tokio::time::timeout(DISC_TIMEOUT, client.resolve(me)).await {
            Ok(Ok(p)) => match EndpointInfo::from_pkarr_signed_packet(&p) {
                Ok(info) => judge_own_record(&home, &record_relays(&info), p.timestamp().as_micros(), now_us()),
                Err(e) => (disc::FAILED, format!("dns.iroh.link's record for you doesn't read ({})", scrub(&format!("{e:#}"))), 0),
            },
            Ok(Err(e)) => {
                let t = scrub(&format!("{e:#}"));
                if t.contains("404") {
                    (disc::NOT_FOUND, "dns.iroh.link has no record for your code: this PC's publishes aren't getting through, so friends' discovery can't find you".to_string(), 0)
                } else {
                    (disc::FAILED, format!("couldn't ask dns.iroh.link for your record: {}", tls_words(&t)), 0)
                }
            }
            Err(_) => (disc::FAILED, format!("dns.iroh.link didn't answer in {} s", DISC_TIMEOUT.as_secs()), 0),
        };
        // the DNS path (what friends' discovery also uses, and this PC's own look-ups of friends)
        if let Ok(dns) = ep.dns_resolver() {
            match tokio::time::timeout(DISC_TIMEOUT, dns.lookup_endpoint_by_id(&me, N0_DNS_ENDPOINT_ORIGIN_PROD)).await {
                Ok(Ok(_)) => words += "; DNS look-ups of iroh records work here",
                Ok(Err(e)) => {
                    words += &format!("; DNS look-ups of iroh records fail on this PC ({})", scrub(&format!("{e:#}")));
                    if code == disc::OK {
                        code = disc::DNS_FAILED;
                    }
                }
                Err(_) => {
                    words += "; DNS look-ups of iroh records time out on this PC";
                    if code == disc::OK {
                        code = disc::DNS_FAILED;
                    }
                }
            }
        }
        let mut g = shared.lock();
        let h = &mut g.health;
        h.checks = h.checks.wrapping_add(1);
        if h.discovery != code || h.discovery_detail != words || h.clock_skew_s != skew {
            h.discovery = code;
            h.discovery_detail = words;
            h.clock_skew_s = skew;
            h.updates = h.updates.wrapping_add(1);
        }
    }
}

/// 0252: a friend's record at n0's pkarr server, in words (after a failed dial)
async fn lookup_friend(shared: Arc<Shared>, ep: Endpoint, id: [u8; 32]) {
    let words = match (pkarr_client(&ep), PublicKey::from_bytes(&id)) {
        (Some(c), Ok(pk)) => match tokio::time::timeout(DISC_TIMEOUT, c.resolve(pk)).await {
            Ok(Ok(p)) => match EndpointInfo::from_pkarr_signed_packet(&p) {
                Ok(info) => judge_friend_record(&record_relays(&info), p.timestamp().as_micros(), now_us()),
                Err(e) => format!("dns.iroh.link's record for them doesn't read ({})", scrub(&format!("{e:#}"))),
            },
            Ok(Err(e)) => {
                let t = scrub(&format!("{e:#}"));
                if t.contains("404") {
                    "dns.iroh.link has no record for them (their publishes don't get through, or they haven't run Cemu lately)".to_string()
                } else {
                    format!("couldn't ask dns.iroh.link about them: {}", tls_words(&t))
                }
            }
            Err(_) => format!("dns.iroh.link didn't answer about them in {} s", DISC_TIMEOUT.as_secs()),
        },
        _ => "discovery isn't available".to_string(),
    };
    let mut g = shared.lock();
    if let Some(f) = friend_mut(&mut g, &id) {
        f.disc_busy = false;
        f.disc_at = Some(Instant::now());
        if f.disc != words {
            f.disc = words;
            f.detail_updates = f.detail_updates.wrapping_add(1);
        }
    }
}

/// 0252: a failed dial: its kind and words kept for the friend (and discovery asked about them, at most every DISC_FRIEND_EVERY),
/// then the next dial after the back-off
fn dial_failed(shared: &Arc<Shared>, cfg: &Config, ep: &Endpoint, id: &[u8; 32], code: i32, text: String) {
    let ask = {
        let mut g = shared.lock();
        let mut ask = false;
        if let Some(f) = friend_mut(&mut g, id) {
            f.dial_failures = f.dial_failures.wrapping_add(1);
            f.dial_reason = code;
            f.dial_error = text;
            f.detail_updates = f.detail_updates.wrapping_add(1);
            if cfg.relay.is_none() && cfg.flags & flags::NO_DISCOVERY == 0 && !f.disc_busy && f.disc_at.map(|t| t.elapsed() >= DISC_FRIEND_EVERY).unwrap_or(true) {
                f.disc_busy = true;
                ask = true;
            }
        }
        schedule_retry(&mut g, id, FriendState::Offline, code);
        ask
    };
    if ask {
        tokio::spawn(lookup_friend(shared.clone(), ep.clone(), *id));
    }
}

fn friend_mut<'a>(g: &'a mut Inner, id: &[u8; 32]) -> Option<&'a mut Friend> {
    g.friends.iter_mut().find(|f| &f.id == id)
}

/// After a failed dial / a lost connection: the next dial after the back-off.
fn schedule_retry(g: &mut Inner, id: &[u8; 32], state: FriendState, reason: i32) {
    let (min, max, pending) = (g.retry_min_ms, g.retry_max_ms, g.pending_ms);
    if let Some(f) = friend_mut(g, id) {
        f.dialing = false;
        let wait = if state == FriendState::Pending {
            pending
        } else {
            f.backoff_ms = if f.backoff_ms == 0 { min } else { (f.backoff_ms * 2).min(max) };
            f.backoff_ms
        };
        f.next_dial = Instant::now() + Duration::from_millis(wait);
        f.set_state(state, reason);
    }
}

async fn dial(shared: Arc<Shared>, cfg: Config, ep: Endpoint, id: [u8; 32], hint: u8) {
    let Ok(pk) = PublicKey::from_bytes(&id) else { return };
    let mut addr = EndpointAddr::new(pk);
    if hint == HINT_CUSTOM {
        if let Some(u) = &cfg.relay {
            addr = addr.with_relay_url(u.clone());
        }
    } else if let Some(u) = n0_relay(hint) {
        addr = addr.with_relay_url(u);
    }
    // 0252: also through n0's relays (a code made with n0's relays names none: discovery alone found the friend before) and the
    // relay the friend was last reached on; discovery still runs alongside (iroh sends the handshake on every path it knows)
    {
        let g = shared.lock();
        for u in &g.dial_relays {
            addr = addr.with_relay_url(u.clone());
        }
        if let Some(u) = g.friends.iter().find(|f| f.id == id).and_then(|f| f.last_relay.clone()) {
            addr = addr.with_relay_url(u);
        }
    }
    let tried = format!(
        "{} relay{}{}",
        addr.relay_urls().count(),
        if addr.relay_urls().count() == 1 { "" } else { "s" },
        if cfg.relay.is_none() && cfg.flags & flags::NO_DISCOVERY == 0 { " and discovery" } else { "" }
    );
    let r = tokio::time::timeout(DIAL_TIMEOUT, ep.connect(addr, ALPN)).await;
    match r {
        Ok(Ok(conn)) => install(shared, conn, true),
        Ok(Err(e)) => {
            let (code, text) = classify_connect_error(&e);
            dial_failed(&shared, &cfg, &ep, &id, code, format!("{text} (tried {tried})"))
        }
        Err(_) => dial_failed(
            &shared,
            &cfg,
            &ep,
            &id,
            err::TIMEOUT,
            format!("no answer in {} s (tried {tried})", DIAL_TIMEOUT.as_secs()),
        ),
    }
}

/// A connection with a handshake done, dialed by this side or accepted: kept when its remote is in the list (and it is the
/// pair's one connection), else closed.
fn install(shared: Arc<Shared>, conn: Connection, dialed: bool) {
    let remote = *conn.remote_id().as_bytes();
    let token;
    {
        let mut g = shared.lock();
        if g.closing {
            conn.close(varint(close::BYE), b"bye");
            return;
        }
        let my_id = g.my_id;
        token = g.next_token;
        g.next_token += 1;
        let Some(f) = friend_mut(&mut g, &remote) else {
            drop(g);
            conn.close(varint(close::NOT_ADDED), b"not in the list");
            let mut g = shared.lock();
            g.refused = g.refused.wrapping_add(1);
            if !g.incoming.contains(&remote) && g.incoming.len() < MAX_INCOMING {
                g.incoming.push(remote);
            }
            g.updates = g.updates.wrapping_add(1);
            return;
        };
        // the pair's canonical connection: the one the smaller endpoint id dialed
        let canonical = dialed == (my_id < remote);
        if let Some((_, old)) = &f.conn {
            if !canonical {
                if dialed {
                    f.dialing = false;
                }
                drop(g);
                conn.close(varint(close::DUPLICATE), b"duplicate");
                return;
            }
            old.close(varint(close::DUPLICATE), b"duplicate");
        }
        f.conn = Some((token, conn.clone()));
        f.dialing = false;
        f.backoff_ms = 0;
        f.connections = f.connections.wrapping_add(1);
        f.sent_seq = 0;
        f.sent_at = None;
        f.picture_sent = 0;
        // 0252: the relay this friend is reached on (dialed through next time too)
        if let Some(u) = conn.paths().iter().find(|p| p.is_selected()).and_then(|p| match p.remote_addr() {
            TransportAddr::Relay(u) => Some(u.clone()),
            _ => None,
        }) {
            if f.last_relay.as_ref() != Some(&u) {
                f.last_relay = Some(u);
                f.detail_updates = f.detail_updates.wrapping_add(1);
            }
        }
        if f.state != FriendState::Online {
            f.set_state(FriendState::Connecting, 0);
        }
    }
    // the friend's state messages
    {
        let (s, c) = (shared.clone(), conn.clone());
        tokio::spawn(async move {
            while let Ok(d) = c.read_datagram().await {
                let Some((_seq, presence, profile)) = decode_state(&d) else {
                    c.close(varint(close::BAD), b"bad message");
                    break;
                };
                let mut g = s.lock();
                let Some(f) = friend_mut(&mut g, &remote) else { break };
                if f.conn.as_ref().map(|(t, _)| *t) != Some(token) {
                    break;
                }
                let changed = f.presence != presence || f.profile != profile || f.state != FriendState::Online;
                if changed {
                    f.presence = presence;
                    f.profile = profile;
                    f.set_state(FriendState::Online, 0);
                }
            }
        });
    }
    // 0225: the friend's pictures (each on its own stream; anything else on a stream is dropped, the connection kept)
    {
        let (s, c) = (shared.clone(), conn.clone());
        tokio::spawn(async move {
            while let Ok(mut r) = c.accept_uni().await {
                let s2 = s.clone();
                tokio::spawn(async move {
                    let Ok(Ok(d)) = tokio::time::timeout(PICTURE_TIMEOUT, r.read_to_end(MAX_PICTURE + 9)).await else { return };
                    if let Some(n) = decode_note(&d) {
                        // 0256: a note (the last kept)
                        let mut g = s2.lock();
                        let Some(f) = friend_mut(&mut g, &remote) else { return };
                        if f.conn.as_ref().map(|(t, _)| *t) != Some(token) {
                            return;
                        }
                        f.note = n;
                        f.note_updates = f.note_updates.wrapping_add(1);
                        f.updates = f.updates.wrapping_add(1);
                        return;
                    }
                    let Some(p) = decode_picture(&d) else { return };
                    let mut g = s2.lock();
                    let Some(f) = friend_mut(&mut g, &remote) else { return };
                    if f.conn.as_ref().map(|(t, _)| *t) != Some(token) {
                        return;
                    }
                    if f.picture != p || f.picture_updates == 0 {
                        f.picture = p;
                        f.picture_updates = f.picture_updates.wrapping_add(1);
                        f.updates = f.updates.wrapping_add(1);
                    }
                });
            }
        });
    }
    // its end
    tokio::spawn(async move {
        let reason = conn.closed().await;
        let mut g = shared.lock();
        let Some(f) = friend_mut(&mut g, &remote) else { return };
        if f.conn.as_ref().map(|(t, _)| *t) != Some(token) {
            return; // replaced by the pair's other connection, or this side removed the friend
        }
        f.conn = None;
        let code = match &reason {
            ConnectionError::ApplicationClosed(a) => u64::from(a.error_code) as i32,
            ConnectionError::LocallyClosed => 0,
            _ => err::CONNECTION_LOST,
        };
        if g.closing {
            return;
        }
        match code as u32 {
            close::NOT_ADDED | close::REMOVED => schedule_retry(&mut g, &remote, FriendState::Pending, code),
            close::DUPLICATE => {
                // the other side kept the pair's other connection (it comes, or is there already on their side): ask again soon
                if let Some(f) = friend_mut(&mut g, &remote) {
                    f.dialing = false;
                    f.next_dial = Instant::now() + Duration::from_millis(500);
                }
            }
            _ => {
                if let Some(f) = friend_mut(&mut g, &remote) {
                    f.backoff_ms = 0;
                }
                schedule_retry(&mut g, &remote, FriendState::Offline, code)
            }
        }
    });
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn picture_stream_roundtrip() {
        let p: Vec<u8> = (0..5000u32).map(|i| (i * 7) as u8).collect();
        let b = encode_picture(&p);
        assert_eq!(&b[..5], b"S4FI\x01");
        assert_eq!(decode_picture(&b).unwrap(), p);
        assert_eq!(decode_picture(&encode_picture(&[])).unwrap(), Vec::<u8>::new());
        let mut bad = b.to_vec();
        bad.pop();
        assert!(decode_picture(&bad).is_none());
        bad = b.to_vec();
        bad[4] = 2;
        assert!(decode_picture(&bad).is_none());
        assert!(decode_picture(&encode_picture(&vec![0u8; MAX_PICTURE + 1])).is_none());
    }

    #[test]
    fn state_message_roundtrip() {
        let d = encode_state(7, b"pres", b"profile bytes");
        assert_eq!(decode_state(&d), Some((7, b"pres".to_vec(), b"profile bytes".to_vec())));
        assert_eq!(decode_state(&d[..d.len() - 1]), None);
        let mut bad = d.to_vec();
        bad[0] = b'X';
        assert_eq!(decode_state(&bad), None);
        let big = encode_state(1, &[0u8; MAX_PRESENCE], &[0u8; MAX_PROFILE]);
        assert!(decode_state(&big).is_some());
        assert!(big.len() <= 13 + MAX_PRESENCE + MAX_PROFILE);
    }

    #[test]
    fn scrub_takes_addresses_and_ids_out() {
        let z = SecretKey::generate().public().to_z32();
        assert_eq!(z.len(), 52);
        let t = scrub(&format!("failed to connect to 192.168.1.20:4433 via [2001:db8::1]:7842 and fe80::1%3, relay https://use1-1.relay.n0.iroh.link./ id 3f1a9c0e2b77 z32 _iroh.{z}.dns.iroh.link.\nline two"));
        assert!(!t.contains(&z), "{t}");
        assert!(!t.contains("192.168"), "{t}");
        assert!(!t.contains("2001:db8"), "{t}");
        assert!(!t.contains("fe80"), "{t}");
        assert!(!t.contains("3f1a9c0e2b77"), "{t}");
        assert!(t.contains("use1-1.relay.n0.iroh.link"), "host names stay: {t}");
        assert!(t.contains("<address>") && t.contains("<id>"), "{t}");
        assert!(!t.contains('\n'));
        assert_eq!(scrub("timed out: no answer"), "timed out: no answer", "plain words stay");
        assert_eq!(scrub("HTTP status 404 Not Found"), "HTTP status 404 Not Found");
        assert!(scrub(&"x".repeat(1000)).len() <= 230);
        let mut buf = [0u8; 8];
        put_text(&mut buf, "abcdé fgh");
        assert_eq!(buf[7], 0);
        assert!(std::str::from_utf8(&buf[..buf.iter().position(|&b| b == 0).unwrap()]).is_ok());
    }

    #[test]
    fn own_record_judged() {
        let now = 1_800_000_000_000_000u64;
        let home = "use1-1.relay.n0.iroh.link";
        let (c, w, k) = judge_own_record(home, &[home.to_string()], now - 60_000_000, now);
        assert_eq!((c, k), (disc::OK, 0));
        assert!(w.contains("published") && w.contains("60 s ago"), "{w}");
        // the record names the relay of an earlier run (another region): friends' discovery sends them there
        let (c, w, _) = judge_own_record(home, &["euc1-1.relay.n0.iroh.link".to_string()], now - 60_000_000, now);
        assert_eq!(c, disc::OTHER_RELAY);
        assert!(w.contains("euc1-1") && w.contains(home), "{w}");
        // not renewed for an hour: the publishes don't get through
        let (c, w, _) = judge_own_record(home, &[home.to_string()], now - 3_600_000_000, now);
        assert_eq!(c, disc::STALE);
        assert!(w.contains("60 min ago"), "{w}");
        assert_eq!(judge_own_record(home, &[], now, now).0, disc::OTHER_RELAY);
        // signed 10 minutes ahead of this PC's clock: the clock sign
        let (c, w, k) = judge_own_record(home, &[home.to_string()], now + 600_000_000, now);
        assert_eq!((c, k), (disc::OK, 600));
        assert!(w.contains("600 s ahead"), "{w}");
        // a minute ahead is no sign (clocks differ a little)
        assert_eq!(judge_own_record(home, &[home.to_string()], now + 60_000_000, now).2, 0);
    }

    #[test]
    fn friend_record_judged() {
        let now = 1_800_000_000_000_000u64;
        let w = judge_friend_record(&["aps1-1.relay.n0.iroh.link".to_string()], now - 120_000_000, now);
        assert!(w.contains("aps1-1.relay.n0.iroh.link") && w.contains("2 min ago"), "{w}");
        assert!(judge_friend_record(&[], now - 7_200_000_000, now).contains("old"));
        assert!(judge_friend_record(&["x".to_string()], now + 900_000_000, now).contains("ahead"));
    }

    #[test]
    fn new_error_words() {
        for c in [err::NO_ROUTE, err::REFUSED, err::TLS, err::KEY_IN_USE, err::TIMEOUT, err::CONNECTION_LOST] {
            assert_ne!(err::text(c), "unknown error", "{c}");
        }
        assert_eq!(err::MIN, err::KEY_IN_USE);
        assert_eq!(connection_error_kind(&ConnectionError::TimedOut), err::TIMEOUT);
        assert_eq!(connection_error_kind(&ConnectionError::Reset), err::REFUSED);
        assert_eq!(connection_error_kind(&ConnectionError::VersionMismatch), err::TLS);
    }

    #[test]
    fn codes_for_keys() {
        let s = new_secret();
        let c = code_for_secret(&s, false);
        assert_eq!(check_friend_code(&c), err::OK);
        assert_eq!(code_for_secret(&s, false), c, "the same key always gives the same code");
        assert_ne!(code_for_secret(&new_secret(), false), c);
        let (hint, id) = code::decode_friend(&c).unwrap();
        assert_eq!(hint, HINT_NONE);
        assert_eq!(&id, SecretKey::from_bytes(&s).public().as_bytes());
        assert_eq!(code::decode_friend(&code_for_secret(&s, true)).unwrap().0, HINT_CUSTOM);
    }
}
