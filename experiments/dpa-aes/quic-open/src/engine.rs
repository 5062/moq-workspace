//! engine: seals the copies on the BlueField-3's AES-GCM engine through engine.c, one context
//! per thread, many seals in flight, header protection as each completes.

use std::ffi::{c_char, c_int, c_void, CString};

use ring::aead::quic::{HeaderProtectionKey, AES_128};

use super::*;

const TAG: usize = 16;

extern "C" {
    fn qe_load(lib_dir: *const c_char) -> c_int;
    fn qe_open(depth: u32) -> *mut c_void;
    fn qe_key(qe: *mut c_void, raw: *const u8) -> *mut c_void;
    fn qe_key_free(key: *mut c_void);
    fn qe_register(addr: *mut c_void, len: usize) -> *mut c_void;
    fn qe_submit(
        qe: *mut c_void,
        mmap: *mut c_void,
        key: *mut c_void,
        start: *mut u8,
        header_len: u32,
        payload_len: u32,
        nonce: *const u8,
        user: u64,
    ) -> c_int;
    fn qe_poll(qe: *mut c_void, done: *mut u64, failed: *mut u32) -> u32;
}

/// One thread's engine context, the buffer it builds its copies in (registered with the
/// engine once, so it must never grow), and its connections' keys
pub struct Engine {
    qe: *mut c_void,
    mmap: *mut c_void,
    buf: Vec<u8>,
    depth: usize,
    in_flight: usize,
    done: Vec<u64>,
    /// By the connection's place in the thread's share: its packet key on the engine, and
    /// the key it was made from
    keys: Vec<(*mut c_void, [u8; 16])>,
    hp: Vec<HeaderProtectionKey>,
}

// DOCA handles, each used by one thread at a time
unsafe impl Send for Engine {}

/// Loads DOCA and opens a context for each share of `conns`, with room for `depth` seals in
/// flight and for each share's copies of an object, and makes its connections' keys.
pub fn start(conns: &[Conn], share: usize, depth: usize) -> Vec<Engine> {
    let dir = CString::new(env!("QUIC_OPEN_DOCA_LIB_DIR")).unwrap();
    assert_eq!(
        unsafe { qe_load(dir.as_ptr()) },
        0,
        "DOCA loaded and a device that seals AES-GCM opened"
    );
    // An object's packets carry at least 1,000 bytes each, in datagrams of at most 1,500
    let room = share * (bytes() / 1000 + 2) * 1500;
    conns
        .chunks(share)
        .map(|conns| {
            let qe = unsafe { qe_open(depth as u32) };
            assert!(!qe.is_null(), "an engine context");
            let mut buf = Vec::<u8>::with_capacity(room);
            let mmap = unsafe { qe_register(buf.as_mut_ptr().cast(), room) };
            assert!(!mmap.is_null(), "the engine registered the thread's buffer");
            let keys = conns.iter().map(|c| (key(qe, &c.key), c.key)).collect();
            let hp = conns
                .iter()
                .map(|c| HeaderProtectionKey::new(&AES_128, &c.hp).unwrap())
                .collect();
            Engine {
                qe,
                mmap,
                buf,
                depth,
                in_flight: 0,
                done: vec![0; depth],
                keys,
                hp,
            }
        })
        .collect()
}

fn key(qe: *mut c_void, raw: &[u8; 16]) -> *mut c_void {
    let key = unsafe { qe_key(qe, raw.as_ptr()) };
    assert!(!key.is_null(), "the engine took a key");
    key
}

/// Writes the object on each connection's stream, builds its copy with
/// offload_build_unsealed, and seals the packets on the engine, keeping up to `depth` in
/// flight and header-protecting each as it completes.
pub fn work(
    engine: &mut Engine,
    conns: &mut [Conn],
    ids: &[server::StreamId],
    data: &[u8],
) -> Work {
    let begin = Instant::now();
    let mut times = [Duration::ZERO; 5];
    let base = engine.buf.as_ptr();
    engine.buf.clear();
    let mut copies = Vec::new();
    // Every packet posted: its connection's place in the share and where it is
    let mut posted: Vec<(usize, server::UnsealedPacket)> = Vec::new();
    for (k, (c, &id)) in conns.iter_mut().zip(ids).enumerate() {
        let conn = c.server.conn();
        let start = Instant::now();
        assert_eq!(conn.send_stream(id).write(data).unwrap(), data.len());
        conn.send_stream(id).finish().unwrap();
        times[0] += start.elapsed();
        let start = Instant::now();
        let packets = conn.offload_build_unsealed(start, id, &mut engine.buf);
        times[1] += start.elapsed();
        assert_eq!(
            engine.buf.as_ptr(),
            base,
            "the registered buffer never moves"
        );
        copies.push(
            packets
                .iter()
                .map(|p| p.datagram.clone())
                .collect::<Vec<_>>(),
        );
        for p in packets {
            // RFC 9001 6: a key update moves key and IV one step on. The stack starts one
            // on its own early in a connection, so it can fall inside a copy.
            if p.key_phase != c.phase {
                c.secret = expand::<32>(&c.secret, "quic ku").to_vec();
                (c.key, c.iv, c.phase) = (
                    expand(&c.secret, "quic key"),
                    expand(&c.secret, "quic iv"),
                    !c.phase,
                );
            }
            // The engine's new key: rare, and not counted. The old one goes once no seal in
            // flight uses it.
            if engine.keys[k].1 != c.key {
                while engine.in_flight > 0 {
                    collect(engine, &posted, &mut times);
                }
                unsafe { qe_key_free(engine.keys[k].0) };
                engine.keys[k] = (key(engine.qe, &c.key), c.key);
            }
            while engine.in_flight == engine.depth {
                collect(engine, &posted, &mut times);
            }
            let mut nonce = c.iv;
            for (n, b) in nonce[4..].iter_mut().zip(p.number.to_be_bytes()) {
                *n ^= b;
            }
            let start = Instant::now();
            let datagram = &mut engine.buf[p.datagram.clone()];
            let submitted = unsafe {
                qe_submit(
                    engine.qe,
                    engine.mmap,
                    engine.keys[k].0,
                    datagram.as_mut_ptr(),
                    p.header_len as u32,
                    (datagram.len() - p.header_len - TAG) as u32,
                    nonce.as_ptr(),
                    posted.len() as u64,
                )
            };
            times[2] += start.elapsed();
            assert_eq!(submitted, 0, "the engine took a seal");
            engine.in_flight += 1;
            posted.push((k, p));
        }
    }
    while engine.in_flight > 0 {
        collect(engine, &posted, &mut times);
    }
    let wall = begin.elapsed();
    let copies = copies
        .into_iter()
        .map(|copy| copy.into_iter().map(|d| engine.buf[d].to_vec()).collect())
        .collect();
    Work {
        times,
        wall,
        copies,
    }
}

/// Takes the seals the engine has finished and header-protects their packets (RFC 9001 5.4).
/// A poll that finds none counts as waiting.
fn collect(
    engine: &mut Engine,
    posted: &[(usize, server::UnsealedPacket)],
    times: &mut [Duration; 5],
) {
    let start = Instant::now();
    let mut failed = 0;
    let n = unsafe { qe_poll(engine.qe, engine.done.as_mut_ptr(), &mut failed) } as usize;
    assert_eq!(failed, 0, "the engine sealed every packet");
    if n == 0 {
        times[4] += start.elapsed();
        return;
    }
    for &user in &engine.done[..n] {
        let (k, p) = &posted[user as usize];
        let d = &mut engine.buf[p.datagram.clone()];
        let pn_len = usize::from(d[0] & 0b11) + 1;
        let pn = p.header_len - pn_len;
        let mask = engine.hp[*k].new_mask(&d[pn + 4..pn + 20]).unwrap();
        d[0] ^= mask[0] & 0x1f;
        for (b, m) in d[pn..p.header_len].iter_mut().zip(&mask[1..]) {
            *b ^= m;
        }
    }
    engine.in_flight -= n;
    times[3] += start.elapsed();
}
