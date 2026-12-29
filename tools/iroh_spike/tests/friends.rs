//! 0213: the Friend Code service between three players on a local relay (no internet needed): the mutual check, presence
//! and profile, removal, a restart with the same key, the refused stranger.
use std::time::{Duration, Instant};

use iroh_relay::server::{RelayConfig, RelayUrls, Server, ServerConfig};
use smash4_iroh::{
    err, flags,
    friends::{close, code_for_secret, disc, new_secret, svc, FriendInfo, FriendState, Friends},
};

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
        std::thread::sleep(Duration::from_millis(25));
    }
}

fn start(relay: &str, secret: &[u8; 32]) -> Friends {
    let f = Friends::new(secret, Some(relay), flags::NO_DISCOVERY).unwrap();
    assert_eq!(f.set_retry(300, 1500, 700), err::OK);
    wait_for("the relay", 20, || f.status().state == svc::ONLINE);
    f
}

fn info(f: &Friends, code: &str) -> Option<FriendInfo> {
    (0..f.friend_count()).map(|i| f.friend_info(i).unwrap()).find(|i| {
        let n = i.code.iter().position(|&b| b == 0).unwrap();
        std::str::from_utf8(&i.code[..n]).unwrap() == code
    })
}

fn state(f: &Friends, code: &str) -> Option<FriendState> {
    info(f, code).map(|i| match i.state {
        0 => FriendState::Offline,
        1 => FriendState::Connecting,
        2 => FriendState::Pending,
        3 => FriendState::Online,
        s => panic!("state {s}"),
    })
}

fn blob(i: &FriendInfo) -> (Vec<u8>, Vec<u8>) {
    (i.presence[..i.presence_len as usize].to_vec(), i.profile[..i.profile_len as usize].to_vec())
}

#[test]
fn mutual_presence_removal_and_restart() {
    let rt = tokio::runtime::Runtime::new().unwrap();
    let (_relay, url) = rt.block_on(local_relay());
    let (ka, kb, kc) = (new_secret(), new_secret(), new_secret());
    let a = start(&url, &ka);
    let b = start(&url, &kb);
    let c = start(&url, &kc);
    let (ca, cb, cc) = (a.my_code(), b.my_code(), c.my_code());
    assert_eq!(ca, code_for_secret(&ka, true), "the code is the key's, known before any network");
    assert_eq!(ca.len(), 71);
    assert!(ca != cb && cb != cc && ca != cc);

    // codes that aren't friends' codes, and one's own
    assert_eq!(a.add(&ca), err::OWN_CODE);
    assert_eq!(a.add("12345"), err::CODE_LENGTH);
    assert_eq!(a.friend_count(), 0);

    a.set_profile(b"A's profile");
    a.set_presence(b"A online");
    b.set_profile(b"B's profile");
    b.set_presence(b"B online");

    // one side only: A adds B; B hasn't added A: A sees B pending, B refused one connection, B's list stays empty
    assert_eq!(a.add(&cb), err::OK);
    assert_eq!(a.add(&cb.to_lowercase().replace('-', "")), err::OK, "the same code spelled another way isn't a second friend");
    assert_eq!(a.friend_count(), 1);
    wait_for("A sees B pending", 20, || state(&a, &cb) == Some(FriendState::Pending));
    assert_eq!(info(&a, &cb).unwrap().reason, close::NOT_ADDED as i32);
    assert!(b.status().refused >= 1);
    assert_eq!(b.status().incoming, 1, "0216: one player added B's code (however often A asked)");
    assert_eq!(b.friend_count(), 0);
    assert_eq!(info(&a, &cb).unwrap().profile_len, 0, "nothing of B's reaches A before B adds A");

    // B adds A: both online, each with the other's profile and presence; A leaves B's incoming count
    assert_eq!(b.add(&ca), err::OK);
    assert_eq!(b.status().incoming, 0);
    wait_for("both online", 20, || state(&a, &cb) == Some(FriendState::Online) && state(&b, &ca) == Some(FriendState::Online));
    wait_for("the blobs", 10, || {
        blob(&info(&a, &cb).unwrap()) == (b"B online".to_vec(), b"B's profile".to_vec())
            && blob(&info(&b, &ca).unwrap()) == (b"A online".to_vec(), b"A's profile".to_vec())
    });
    assert_eq!(a.status().online, 1);
    assert!(info(&a, &cb).unwrap().rtt_ms >= 0);

    // a presence change reaches the friend at once (not at the heartbeat)
    b.set_presence(b"B in a room");
    let t = Instant::now();
    wait_for("the new presence", 5, || blob(&info(&a, &cb).unwrap()).0 == b"B in a room");
    assert!(t.elapsed() < Duration::from_secs(3));

    // a stranger with A's code (C) is refused: C sees A pending, A's list doesn't change, nothing of A's reaches C
    let refused_before = a.status().refused;
    assert_eq!(c.add(&ca), err::OK);
    wait_for("C sees A pending", 20, || state(&c, &ca) == Some(FriendState::Pending));
    assert!(a.status().refused > refused_before);
    assert_eq!(a.status().incoming, 1, "0216: C counted once, B (a friend now) not");
    assert_eq!(a.friend_count(), 1);
    assert_eq!(info(&c, &ca).unwrap().profile_len, 0);
    assert_eq!(info(&c, &ca).unwrap().presence_len, 0);

    // one connection per pair, however often both dialed
    std::thread::sleep(Duration::from_millis(1500));
    assert_eq!(state(&a, &cb), Some(FriendState::Online));
    assert_eq!(state(&b, &ca), Some(FriendState::Online));

    // A restarts with the same key: the same code, and B finds A again by itself
    a.close();
    wait_for("B sees A offline", 20, || state(&b, &ca) == Some(FriendState::Offline));
    let a = start(&url, &ka);
    assert_eq!(a.my_code(), ca);
    assert_eq!(a.add(&cb), err::OK);
    a.set_presence(b"A back");
    wait_for("online again", 30, || state(&a, &cb) == Some(FriendState::Online) && state(&b, &ca) == Some(FriendState::Online));
    wait_for("A's new presence", 10, || blob(&info(&b, &ca).unwrap()).0 == b"A back");

    // B removes A: A sees B pending (removed); B's list is empty; A asking again is refused
    assert_eq!(b.remove(&ca), err::OK);
    assert_eq!(b.friend_count(), 0);
    wait_for("A sees B pending again", 20, || state(&a, &cb) == Some(FriendState::Pending));
    let r = info(&a, &cb).unwrap().reason;
    assert!(r == close::REMOVED as i32 || r == close::NOT_ADDED as i32, "reason {r}");
    assert_eq!(b.remove(&ca), err::INVALID_ARG);

    a.close();
    b.close();
    c.close();
}

#[test]
fn bad_codes_without_network() {
    use smash4_iroh::friends::check_friend_code;
    let k = new_secret();
    let code = code_for_secret(&k, false);
    assert_eq!(check_friend_code(&code), err::OK);
    let mut typo: Vec<char> = code.chars().collect();
    typo[3] = if typo[3] == 'A' { 'B' } else { 'A' };
    let typo: String = typo.into_iter().collect();
    assert!(check_friend_code(&typo) < 0);
    // a room invite code isn't a Friend Code
    let room = smash4_iroh::code::encode(&smash4_iroh::Invite { relay_hint: 1, nonce: 5, endpoint_id: [7u8; 32] });
    assert_eq!(check_friend_code(&room), err::NOT_FRIEND_CODE);
}

fn text(b: &[u8]) -> String {
    let n = b.iter().position(|&c| c == 0).unwrap_or(b.len());
    String::from_utf8(b[..n].to_vec()).unwrap()
}

fn index(f: &Friends, code: &str) -> i32 {
    (0..f.friend_count()).find(|&i| {
        let c = f.friend_info(i).unwrap().code;
        text(&c) == code
    }).unwrap()
}

/// 0252: two players homed on two different relays, with no discovery (the case of a player whose discovery records don't get
/// published or looked up): a dial through the code's relay only never reaches the other, and says why (a dial reason, iroh's
/// words without any address, the health's home relay by name only); a dial also sent through the other relay (as every dial
/// is now sent through n0's four relays) reaches them, and the relay they were reached on is kept.
#[test]
fn dials_through_more_relays_reach_a_friend_on_another_relay() {
    let rt = tokio::runtime::Runtime::new().unwrap();
    let (_r1, url1) = rt.block_on(local_relay());
    let (_r2, url2) = rt.block_on(local_relay());
    let (ka, kb) = (new_secret(), new_secret());
    let a = start(&url1, &ka);
    let b = start(&url2, &kb);
    let (ca, cb) = (a.my_code(), b.my_code());

    // the health: the home relay connected, named without its address; discovery off (a relay of one's own)
    let h = a.health();
    assert_eq!(h.relay_connected, 1);
    assert!(h.relay_changes >= 1);
    assert_eq!(h.discovery, disc::OFF);
    assert_eq!(h.code_hint, 5);
    let home = text(&h.home_relay);
    assert!(!home.is_empty() && !home.contains("127.0.0.1"), "{home}");

    assert_eq!(a.add(&cb), err::OK);
    assert_eq!(b.add(&ca), err::OK);
    // each dials through its own relay only (the custom relay's default: no other relays): never reached, a reason kept
    wait_for("A's dial to B fails", 60, || a.friend_detail(index(&a, &cb)).unwrap().dial_failures >= 1);
    let d = a.friend_detail(index(&a, &cb)).unwrap();
    assert!(
        [err::TIMEOUT, err::NO_ROUTE, err::CONNECT_FAILED, err::REFUSED].contains(&d.dial_reason),
        "the dial's kind: {}",
        d.dial_reason
    );
    let words = text(&d.dial_error);
    eprintln!("A to B: reason {}, failures {}, words: {words}; A's home relay: {home}", d.dial_reason, d.dial_failures);
    assert!(!words.is_empty());
    assert!(!words.contains("127.0.0.1"), "no address in the dial's words: {words}");
    assert_eq!(state(&a, &cb), Some(FriendState::Offline));
    assert_eq!(info(&a, &cb).unwrap().reason, d.dial_reason, "the friend's reason is the dial's");
    assert_eq!(text(&d.relay), "", "not reached yet");
    assert_eq!(a.set_dial_relays(&["not a url"]), err::INVALID_ARG);

    // A's dials also go through B's relay: they meet
    assert_eq!(a.set_dial_relays(&[url2.as_str()]), err::OK);
    wait_for("both online", 60, || state(&a, &cb) == Some(FriendState::Online) && state(&b, &ca) == Some(FriendState::Online));
    let d = a.friend_detail(index(&a, &cb)).unwrap();
    let via = text(&d.relay);
    assert!(!via.is_empty() && !via.contains("127.0.0.1"), "the relay B was reached on, by name only: {via}");
    a.close();
    b.close();
}

/// 0256: a note between two friends (the join-back request's carrier): sent on its own stream, the last one kept with a count; too big,
/// not connected and bad indices refused
#[test]
fn notes_between_friends() {
    let rt = tokio::runtime::Runtime::new().unwrap();
    let (_relay, url) = rt.block_on(local_relay());
    let (ka, kb) = (new_secret(), new_secret());
    let a = start(&url, &ka);
    let b = start(&url, &kb);
    let (ca, cb) = (a.my_code(), b.my_code());
    assert_eq!(a.add(&cb), err::OK);
    let ia = index(&a, &cb);
    assert_eq!(a.send_note(ia, b"early"), err::NOT_CONNECTED, "not online yet (B hasn't added A)");
    assert_eq!(b.add(&ca), err::OK);
    wait_for("both online", 30, || state(&a, &cb) == Some(FriendState::Online) && state(&b, &ca) == Some(FriendState::Online));
    let ib = index(&b, &ca);
    let mut buf = [0u8; 600];
    assert_eq!(b.friend_note(ib, &mut buf), Ok((0, 0)));
    assert_eq!(a.send_note(ia, &[0u8; 513]), err::TOO_BIG);
    assert_eq!(a.send_note(99, b"x"), err::INVALID_ARG);
    assert_eq!(a.send_note(ia, b"join me back: CODE"), err::OK);
    wait_for("the note", 15, || b.friend_note(ib, &mut buf).map(|(_, u)| u == 1).unwrap_or(false));
    let (n, _) = b.friend_note(ib, &mut buf).unwrap();
    assert_eq!(&buf[..n], b"join me back: CODE");
    assert_eq!(a.send_note(ia, b"join me back: CODE"), err::OK);
    wait_for("the same note again", 15, || b.friend_note(ib, &mut buf).map(|(_, u)| u == 2).unwrap_or(false));
    let mut small = [0u8; 4];
    assert_eq!(b.friend_note(ib, &mut small).unwrap().0, 18, "the length, nothing copied");
    // a picture still goes (the stream reader takes both)
    assert_eq!(a.set_picture(b"PNG"), err::OK);
    wait_for("the picture", 15, || b.friend_picture(ib, &mut buf).map(|(n, _)| n == 3).unwrap_or(false));
    a.close();
    b.close();
}

/// 0256: the relay check: a relay that answers is "reached"; a port where nothing listens is "NOT reached"; a server that answers TLS with
/// plain bytes (what a filter's block page does: the Dec 28 friend's dns.iroh.link and use1-1, ERR_SSL_PROTOCOL_ERROR in his browser) is
/// named for what it is; never an address in a line
#[test]
fn relay_check_names_a_non_tls_answer() {
    use std::io::{Read, Write};
    let rt = tokio::runtime::Runtime::new().unwrap();
    let (_relay, url) = rt.block_on(local_relay());
    // a "block page" on 443's place: answers any connection with plain HTTP
    let fake = std::net::TcpListener::bind(("127.0.0.1", 0)).unwrap();
    let fake_port = fake.local_addr().unwrap().port();
    std::thread::spawn(move || {
        for s in fake.incoming().flatten() {
            let mut s = s;
            let mut b = [0u8; 1024];
            let _ = s.read(&mut b);
            let _ = s.write_all(b"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 20\r\n\r\n<html>blocked</html>");
        }
    });
    let closed = std::net::TcpListener::bind(("127.0.0.1", 0)).unwrap();
    let closed_port = closed.local_addr().unwrap().port();
    drop(closed);
    let a = start(&url, &new_secret());
    let fake_url = format!("https://localhost:{fake_port}");
    let closed_url = format!("http://127.0.0.1:{closed_port}");
    assert_eq!(a.probe_relays(&["not a url"]), err::INVALID_ARG);
    assert_eq!(a.probe_relays(&[url.as_str(), fake_url.as_str(), closed_url.as_str()]), err::OK);
    let mut lines = Vec::new();
    wait_for("the relay check", 30, || {
        lines = (0..3).map(|i| a.relay_probe(i).unwrap().0).collect::<Vec<_>>();
        lines.iter().all(|l| !l.is_empty())
    });
    eprintln!("relay check: {lines:#?}");
    assert!(lines[0].contains(": reached in "), "{}", lines[0]);
    assert!(lines[1].starts_with("localhost: NOT reached: the answer wasn't TLS"), "{}", lines[1]);
    assert!(lines[2].contains("NOT reached"), "{}", lines[2]);
    assert!(lines.iter().all(|l| !l.contains("127.0.0.1")), "no address: {lines:?}");
    assert_eq!(a.relay_probe(3).err(), Some(err::INVALID_ARG));
    assert!(smash4_iroh::friends::tls_words("client error (Connect): received corrupt message of type InvalidContentType")
        .starts_with("the answer wasn't TLS"));
    assert_eq!(smash4_iroh::friends::tls_words("timed out"), "timed out");
    a.close();
}
