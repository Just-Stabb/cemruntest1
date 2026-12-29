//! In-process tests of the Rust API through a local plain-HTTP relay (no internet needed).
use std::time::{Duration, Instant};

use iroh_relay::server::{RelayConfig, RelayUrls, Server, ServerConfig};
use smash4_iroh::{err, flags, Net, PathKind, State};

async fn local_relay() -> (Server, String) {
    let listener = std::net::TcpListener::bind(("127.0.0.1", 0)).unwrap();
    let url = format!("http://127.0.0.1:{}", listener.local_addr().unwrap().port());
    let mut relay = RelayConfig::from_http_listener(listener).unwrap();
    relay.relay_urls = Some(RelayUrls::new([url.parse().unwrap()]).unwrap());
    let mut config = ServerConfig::default();
    config.relay = Some(relay);
    (Server::spawn(config).await.unwrap(), url)
}

fn wait_for(what: &str, secs: u64, mut f: impl FnMut() -> bool) {
    let t = Instant::now();
    while !f() {
        assert!(t.elapsed() < Duration::from_secs(secs), "timed out waiting for {what}");
        std::thread::sleep(Duration::from_millis(20));
    }
}

fn host_code(host: &Net) -> String {
    let mut code = String::new();
    wait_for("code", 20, || match host.code() {
        Ok(c) => {
            code = c;
            true
        }
        Err(e) => {
            assert_eq!(e, err::PENDING, "{}", err::text(e));
            false
        }
    });
    code
}

fn exchange(host: &Net, guest: &Net, n: u32) -> (u32, u32) {
    let mut buf = [0u8; 2048];
    let (mut got_h, mut got_g) = (0, 0);
    for i in 0..n {
        let msg = i.to_le_bytes();
        assert_eq!(host.send(&msg), err::OK);
        assert_eq!(guest.send(&msg), err::OK);
        std::thread::sleep(Duration::from_millis(5));
        while let Ok(len) = host.recv(&mut buf) {
            if len == 0 {
                break;
            }
            got_h += 1;
        }
        while let Ok(len) = guest.recv(&mut buf) {
            if len == 0 {
                break;
            }
            got_g += 1;
        }
    }
    std::thread::sleep(Duration::from_millis(200));
    while host.recv(&mut buf).unwrap() > 0 {
        got_h += 1;
    }
    while guest.recv(&mut buf).unwrap() > 0 {
        got_g += 1;
    }
    (got_h, got_g)
}

fn connect_pair_code(relay: &str, host_flags: u32, guest_flags: u32) -> (Net, Net, String) {
    let host = Net::new(Some(relay), host_flags | flags::NO_DISCOVERY | flags::NO_PORTMAP).unwrap();
    assert_eq!(host.host(), err::OK);
    let code = host_code(&host);
    assert_eq!(code.len(), 71);
    assert_eq!(host.status().relay_hint, 5, "code should point at the custom relay");
    let guest = Net::new(Some(relay), guest_flags | flags::NO_DISCOVERY | flags::NO_PORTMAP).unwrap();
    assert_eq!(guest.join(&code), err::OK);
    wait_for("connection", 30, || {
        let (h, g) = (host.status(), guest.status());
        assert_ne!(g.state, State::Failed as i32, "guest failed: {}", err::text(g.error));
        h.state == State::Connected as i32 && g.state == State::Connected as i32
    });
    (host, guest, code)
}

fn connect_pair(relay: &str, host_flags: u32, guest_flags: u32) -> (Net, Net) {
    let (h, g, _) = connect_pair_code(relay, host_flags, guest_flags);
    (h, g)
}

#[test]
fn relay_then_direct_and_datagrams() {
    let rt = tokio::runtime::Runtime::new().unwrap();
    let (_server, relay) = rt.block_on(local_relay());
    let (host, guest) = connect_pair(&relay, 0, 0);
    let st = guest.status();
    assert!(st.max_datagram >= 1000, "max datagram {}", st.max_datagram);
    eprintln!("max datagram at connect: {} bytes, path {}", st.max_datagram, st.path);
    // On loopback, hole-punching should move both sides to a direct path quickly.
    wait_for("direct path", 20, || {
        guest.status().path == PathKind::Direct as i32 && host.status().path == PathKind::Direct as i32
    });
    let (h, g) = (host.status(), guest.status());
    eprintln!(
        "host: path {} rtt {}us to-direct {}ms; guest: path {} rtt {}us to-direct {}ms max datagram {}",
        h.path, h.rtt_us, h.ms_to_direct, g.path, g.rtt_us, g.ms_to_direct, g.max_datagram
    );
    let (got_h, got_g) = exchange(&host, &guest, 300);
    assert!(got_h >= 290 && got_g >= 290, "too much loss on loopback: {got_h} {got_g}");
    // Too-large datagram is refused, not sent.
    let big = vec![0u8; 70_000];
    assert_eq!(guest.send(&big), err::TOO_BIG);
    guest.close();
    wait_for("host sees close", 10, || host.status().state == State::Closed as i32);
    assert_eq!(host.status().error, err::PEER_CLOSED);
    host.close();
}

#[test]
fn force_relay_stays_relayed() {
    let rt = tokio::runtime::Runtime::new().unwrap();
    let (_server, relay) = rt.block_on(local_relay());
    let (host, guest) = connect_pair(&relay, 0, flags::FORCE_RELAY);
    let (got_h, got_g) = exchange(&host, &guest, 200);
    assert!(got_h >= 190 && got_g >= 190, "loss over relay: {got_h} {got_g}");
    std::thread::sleep(Duration::from_secs(3));
    let (h, g) = (host.status(), guest.status());
    eprintln!("relay-only: host path {} rtt {}us, guest path {} rtt {}us, max datagram {}", h.path, h.rtt_us, g.path, g.rtt_us, g.max_datagram);
    assert_eq!(g.path, PathKind::Relay as i32);
    assert_eq!(h.path, PathKind::Relay as i32);
    assert_eq!(g.ever_direct, 0);
    guest.close();
    host.close();
}

#[test]
fn old_code_does_not_join_new_room() {
    let rt = tokio::runtime::Runtime::new().unwrap();
    let (_server, relay) = rt.block_on(local_relay());
    let host = Net::new(Some(&relay), flags::NO_DISCOVERY | flags::NO_PORTMAP).unwrap();
    assert_eq!(host.host(), err::OK);
    let old = host_code(&host);
    assert_eq!(host.host(), err::OK); // a new room
    let new = host_code(&host);
    assert_ne!(old, new);
    let guest = Net::new(Some(&relay), flags::NO_DISCOVERY | flags::NO_PORTMAP).unwrap();
    assert_eq!(guest.join(&old), err::OK);
    wait_for("old code to fail", 40, || guest.status().state == State::Failed as i32);
    let e = guest.status().error;
    eprintln!("old code: {}", err::text(e));
    assert!(e == err::TIMEOUT || e == err::CONNECT_FAILED || e == err::ROOM_GONE);
    assert_eq!(host.status().state, State::Waiting as i32);
    guest.close();
    host.close();
}

#[test]
fn bad_codes_are_rejected_without_network() {
    let relay = "http://127.0.0.1:9";
    let n = Net::new(Some(relay), flags::NO_DISCOVERY).unwrap();
    assert_eq!(n.join("ABCDE"), err::CODE_LENGTH);
    assert_eq!(smash4_iroh::check_code("ABCDE"), err::CODE_LENGTH);
    let code = smash4_iroh::code::encode(&smash4_iroh::Invite {
        relay_hint: 5,
        nonce: 1,
        endpoint_id: *iroh::SecretKey::generate().public().as_bytes(),
    });
    assert_eq!(smash4_iroh::check_code(&code), err::OK);
    let mut typo: Vec<char> = code.chars().collect();
    typo[3] = if typo[3] == 'A' { 'B' } else { 'A' };
    let typo: String = typo.into_iter().collect();
    assert_eq!(n.join(&typo), err::CODE_CHECKSUM);
    // A custom-relay code needs a custom relay configured.
    let plain = Net::new(None, flags::NO_DISCOVERY).unwrap();
    assert_eq!(plain.join(&code), err::RELAY_MISMATCH);
    n.close();
    plain.close();
}

#[test]
fn wrong_nonce_is_refused() {
    // Same endpoint, wrong nonce in the code: the handshake fails (ALPN), the host keeps waiting.
    let rt = tokio::runtime::Runtime::new().unwrap();
    let (_server, relay) = rt.block_on(local_relay());
    let host = Net::new(Some(&relay), flags::NO_DISCOVERY | flags::NO_PORTMAP).unwrap();
    assert_eq!(host.host(), err::OK);
    let code = host_code(&host);
    let mut inv = smash4_iroh::code::decode(&code).unwrap();
    inv.nonce ^= 0x5;
    let forged = smash4_iroh::code::encode(&inv);
    let guest = Net::new(Some(&relay), flags::NO_DISCOVERY | flags::NO_PORTMAP).unwrap();
    assert_eq!(guest.join(&forged), err::OK);
    wait_for("wrong nonce to fail", 40, || guest.status().state == State::Failed as i32);
    let e = guest.status().error;
    eprintln!("wrong nonce: {}", err::text(e));
    assert_eq!(e, err::ROOM_GONE);
    assert_eq!(host.status().state, State::Waiting as i32);
    guest.close();
    host.close();
}

#[test]
fn second_guest_is_refused() {
    let rt = tokio::runtime::Runtime::new().unwrap();
    let (_server, relay) = rt.block_on(local_relay());
    let (host, guest, code) = connect_pair_code(&relay, 0, 0);
    let third = Net::new(Some(&relay), flags::NO_DISCOVERY | flags::NO_PORTMAP).unwrap();
    assert_eq!(third.join(&code), err::OK);
    wait_for("third player to fail", 40, || third.status().state == State::Failed as i32);
    eprintln!("second guest: {}", err::text(third.status().error));
    // The first guest is still connected and datagrams still flow.
    assert_eq!(guest.status().state, State::Connected as i32);
    let (got_h, got_g) = exchange(&host, &guest, 50);
    assert!(got_h >= 45 && got_g >= 45);
    third.close();
    guest.close();
    host.close();
}

fn own_code(net: &Net) -> String {
    host_code(net)
}

fn peer_connected(net: &Net, i: i32) -> bool {
    match net.peer_status(i) {
        Ok(s) => {
            assert_ne!(s.state, State::Failed as i32, "peer {i} failed: {}", err::text(s.error));
            s.state == State::Connected as i32
        }
        Err(_) => false,
    }
}

/// 0173: three endpoints in mesh mode: the host's room takes both guests; the second guest dials the first one's code (the host would
/// hand it over); every pair exchanges datagrams on its own connection; a fourth over the room's limit is refused; the legacy
/// one-guest calls keep their meaning
#[test]
fn mesh_of_three() {
    let rt = tokio::runtime::Runtime::new().unwrap();
    let (_server, relay) = rt.block_on(local_relay());
    let f = flags::NO_DISCOVERY | flags::NO_PORTMAP;
    let host = Net::new(Some(&relay), f).unwrap();
    let g1 = Net::new(Some(&relay), f).unwrap();
    let g2 = Net::new(Some(&relay), f).unwrap();
    for n in [&host, &g1, &g2] {
        assert_eq!(n.set_max_peers(2), err::OK);
    }
    assert_eq!(host.set_max_peers(0), err::INVALID_ARG);
    assert_eq!(host.dial("ABCDE"), err::CODE_LENGTH);
    assert_eq!(host.host(), err::OK);
    assert_eq!(g1.host(), err::OK);
    assert_eq!(g2.host(), err::OK);
    let (hc, c1) = (own_code(&host), own_code(&g1));
    let _ = own_code(&g2);
    assert_eq!(g1.dial(&hc), 0);
    assert_eq!(g2.dial(&hc), 0);
    assert_eq!(g2.dial(&c1), 1);
    wait_for("the mesh", 40, || {
        host.peer_count() == 2 && g1.peer_count() == 2 && (0..2).all(|i| peer_connected(&host, i) && peer_connected(&g1, i) && peer_connected(&g2, i))
    });
    assert_eq!(host.peer_status(0).unwrap().role, smash4_iroh::Role::Host as i32);
    assert_eq!(g2.peer_status(1).unwrap().role, smash4_iroh::Role::Guest as i32);
    assert_eq!(host.peer_status(5).err(), Some(err::INVALID_ARG));
    // each pair on its own connection: a tag naming the sender, counted per receiver
    let nets = [&host, &g1, &g2];
    let mut buf = [0u8; 2048];
    // which endpoint each connection reaches (by the tag): the host takes the two guests in the order their handshakes finish, which
    // the concurrent dials above don't fix (0220: the test assumed g1 was the host's connection 0, so it timed out on "g1's close"
    // whenever g2's handshake finished first, about 1 run in 3; the close itself was always seen within milliseconds)
    let mut reach = [[u8::MAX; 2]; 3];
    for round in 0..100u8 {
        for (k, n) in nets.iter().enumerate() {
            for i in 0..n.peer_count() {
                assert_eq!(n.send_to(i, &[k as u8, round]), err::OK);
            }
        }
        std::thread::sleep(Duration::from_millis(3));
    }
    std::thread::sleep(Duration::from_millis(300));
    for (k, n) in nets.iter().enumerate() {
        let mut from = std::collections::BTreeMap::<u8, u32>::new();
        for i in 0..n.peer_count() {
            let mut senders = std::collections::BTreeSet::new();
            while let Ok(len) = n.recv_from(i, &mut buf) {
                if len == 0 {
                    break;
                }
                senders.insert(buf[0]);
                *from.entry(buf[0]).or_default() += 1;
            }
            assert_eq!(senders.len(), 1, "endpoint {k}'s connection {i}: one sender");
            reach[k][i as usize] = *senders.iter().next().unwrap();
        }
        assert_eq!(from.len(), 2, "endpoint {k} heard both others");
        assert!(from.values().all(|&c| c >= 95), "endpoint {k}: {from:?}");
    }
    // the room is full: a fourth endpoint's dial fails; the room stays open (legacy status: waiting)
    let g3 = Net::new(Some(&relay), f).unwrap();
    assert_eq!(g3.set_max_peers(2), err::OK);
    assert_eq!(g3.host(), err::OK);
    let _ = own_code(&g3);
    assert_eq!(g3.dial(&hc), 0);
    wait_for("the fourth refused", 40, || g3.peer_status(0).map(|s| s.state == State::Failed as i32 || s.state == State::Closed as i32).unwrap_or(false));
    assert_eq!(host.status().state, State::Waiting as i32);
    // a guest leaves: the others see its connection closed, theirs stay up
    let conn_to = |k: usize, other: u8| reach[k].iter().position(|&t| t == other).expect("a connection to that endpoint") as i32;
    let (h_g1, h_g2, g2_g1, g2_h) = (conn_to(0, 1), conn_to(0, 2), conn_to(2, 1), conn_to(2, 0));
    assert_eq!((g2_h, g2_g1), (0, 1), "g2's dials keep their reserved indices");
    g1.close();
    wait_for("g1's close", 15, || host.peer_status(h_g1).unwrap().state == State::Closed as i32 && g2.peer_status(g2_g1).unwrap().state == State::Closed as i32);
    assert_eq!(host.peer_status(h_g1).unwrap().error, err::PEER_CLOSED);
    assert!(peer_connected(&host, h_g2) && peer_connected(&g2, g2_h));
    assert_eq!(host.send_to(h_g1, b"x"), err::NOT_CONNECTED);
    assert_eq!(host.send_to(h_g2, b"x"), err::OK);
    g3.close();
    g2.close();
    host.close();
}

/// 0256: a guest whose network can't reach the host's relay (the user's friend on Dec 28: homed on n0's EU relay from North America,
/// every dial of theirs timing out, every dial to them answered; their Join: "its room didn't answer in 30 s"). The host on relay 1, the
/// guest on relay 2, the guest's dials through relay 2 only (it can't reach relay 1): its dial of the host's code finds no path. Given up
/// with peer_close (CLOSED, error OK, kept CLOSED), the host's room dials the guest's own room code back (the join-back: the host's dials
/// also go through relay 2): one connection, the host's side dialed, the guest's side accepted, datagrams both ways.
#[test]
fn join_back_when_the_guest_cant_reach_the_hosts_relay() {
    let rt = tokio::runtime::Runtime::new().unwrap();
    let (_r1, url1) = rt.block_on(local_relay());
    let (_r2, url2) = rt.block_on(local_relay());
    let f = flags::NO_DISCOVERY | flags::NO_PORTMAP;
    let host = Net::new(Some(&url1), f).unwrap();
    let guest = Net::new(Some(&url2), f).unwrap();
    for n in [&host, &guest] {
        assert_eq!(n.set_max_peers(4), err::OK);
        assert_eq!(n.host(), err::OK);
    }
    assert_eq!(guest.set_dial_relays(&["not a url"]), err::INVALID_ARG);
    assert_eq!(guest.set_dial_relays(&[url2.as_str()]), err::OK);
    assert_eq!(host.set_dial_relays(&[url1.as_str(), url2.as_str()]), err::OK);
    let (hc, gc) = (own_code(&host), own_code(&guest));
    // the forward dial: no path in 4 s (the host listens on relay 1 only)
    let fwd = guest.dial(&hc);
    assert_eq!(fwd, 0);
    std::thread::sleep(Duration::from_secs(4));
    let s = guest.peer_status(fwd).unwrap();
    assert_eq!(s.state, State::Connecting as i32, "the forward dial has no path: {}", err::text(s.error));
    assert_eq!(host.peer_count(), 0, "nothing reached the host");
    // given up: CLOSED, error OK
    assert_eq!(guest.peer_close(fwd), err::OK);
    assert_eq!(guest.peer_close(9), err::INVALID_ARG);
    let s = guest.peer_status(fwd).unwrap();
    assert_eq!((s.state, s.error), (State::Closed as i32, err::OK));
    // the join-back: the host dials the guest's own room
    let back = host.dial(&gc);
    assert_eq!(back, 0);
    wait_for("the join-back", 30, || {
        peer_connected(&host, back) && guest.peer_count() == 2 && guest.peer_status(1).map(|s| s.state == State::Connected as i32).unwrap_or(false)
    });
    assert_eq!(host.peer_status(back).unwrap().role, smash4_iroh::Role::Guest as i32, "the host dialed it");
    assert_eq!(guest.peer_status(1).unwrap().role, smash4_iroh::Role::Host as i32, "the guest's room accepted it");
    assert_eq!(guest.peer_status(fwd).unwrap().state, State::Closed as i32, "the given-up dial stays closed");
    let mut buf = [0u8; 64];
    let (mut at_host, mut at_guest) = (0, 0);
    for i in 0..50u8 {
        assert_eq!(host.send_to(back, &[i]), err::OK);
        assert_eq!(guest.send_to(1, &[i]), err::OK);
        std::thread::sleep(Duration::from_millis(3));
    }
    std::thread::sleep(Duration::from_millis(300));
    while host.recv_from(back, &mut buf).unwrap() > 0 {
        at_host += 1;
    }
    while guest.recv_from(1, &mut buf).unwrap() > 0 {
        at_guest += 1;
    }
    assert!(at_host >= 45 && at_guest >= 45, "datagrams: at the host {at_host}, at the guest {at_guest}");
    // the connection the join-back made upgrades to a direct path as any other (the match runs at direct latency, not the relay's)
    wait_for("the direct path", 20, || {
        host.peer_status(back).map(|s| s.path == PathKind::Direct as i32).unwrap_or(false)
            && guest.peer_status(1).map(|s| s.path == PathKind::Direct as i32).unwrap_or(false)
    });
    let (hs, gs) = (host.peer_status(back).unwrap(), guest.peer_status(1).unwrap());
    assert_eq!((hs.first_path, hs.ever_direct, gs.ever_direct), (PathKind::Relay as i32, 1, 1), "relay first, then direct");
    eprintln!("join-back: direct after {} ms (host side), RTT {} us", hs.ms_to_direct, hs.rtt_us);
    // the events (0256's log lines): the rooms' home relays, the guest's dial through its relay, the host's dial back connected, the
    // guest's room accepting it; no address, no code
    let events = |n: &Net| std::iter::from_fn(|| n.take_event()).collect::<Vec<String>>();
    let (he, ge) = (events(&host), events(&guest));
    eprintln!("host events: {he:#?}\nguest events: {ge:#?}");
    for e in he.iter().chain(ge.iter()) {
        assert!(!e.contains("127.0.0.1") && !e.contains(&hc) && !e.contains(&gc), "no address or code in an event: {e}");
    }
    assert!(he.iter().any(|e| e.starts_with("the room opened: its home relay a relay of one's own")), "{he:?}");
    assert!(he.iter().any(|e| e.starts_with("dialing a room: its code names a relay of one's own") && e.contains("; through 2 relays")), "{he:?}");
    assert!(he.iter().any(|e| e.starts_with("the dial connected after")), "{he:?}");
    assert!(ge.iter().any(|e| e.starts_with("dialing a room: its code names a relay of one's own") && e.contains("; through 1 relay ")), "{ge:?}");
    // the given-up forward dial never connects later (its task stopped: iroh knows the host's addresses by now, it would otherwise reach
    // the host's room as a second connection of the same PC)
    assert!(!ge.iter().any(|e| e.starts_with("the dial connected")), "{ge:?}");
    assert!(!he.iter().any(|e| e.starts_with("a connection attempt came: accepted")), "{he:?}");
    assert_eq!((host.peer_count(), guest.peer_count()), (1, 2));
    assert!(ge.iter().any(|e| e.starts_with("a connection attempt came: accepted after") && e.contains("through the relay")), "{ge:?}");
    assert_eq!(guest.take_event(), None);
    // a connected one closed: the other side sees PEER_CLOSED
    assert_eq!(guest.peer_close(1), err::OK);
    wait_for("the host sees the close", 15, || host.peer_status(back).unwrap().state == State::Closed as i32);
    assert_eq!(host.peer_status(back).unwrap().error, err::PEER_CLOSED);
    guest.close();
    host.close();
}

/// 0256: the dial relays reach a host whose code names no reachable relay: the guest on relay 2 with relay 1 among its dial relays
/// joins (the one-guest join too, not only mesh dials)
#[test]
fn dial_relays_reach_a_host_on_another_relay() {
    let rt = tokio::runtime::Runtime::new().unwrap();
    let (_r1, url1) = rt.block_on(local_relay());
    let (_r2, url2) = rt.block_on(local_relay());
    let f = flags::NO_DISCOVERY | flags::NO_PORTMAP;
    let host = Net::new(Some(&url1), f).unwrap();
    assert_eq!(host.host(), err::OK);
    let code = host_code(&host);
    let guest = Net::new(Some(&url2), f).unwrap();
    assert_eq!(guest.set_dial_relays(&[url1.as_str()]), err::OK);
    assert_eq!(guest.join(&code), err::OK);
    wait_for("the join", 30, || guest.status().state == State::Connected as i32 && host.status().state == State::Connected as i32);
    let (h, g) = exchange(&host, &guest, 50);
    assert!(h >= 45 && g >= 45, "{h} / {g}");
    guest.close();
    host.close();
}
