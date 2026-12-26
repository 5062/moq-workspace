//! engine: seals the copies on the BlueField-3's AES-GCM engine, through DOCA (engine.c) or
//! DPDK (dpdk.c), one context per thread, many seals in flight and posted in groups, header
//! protection as each completes.

use std::{ffi::c_int, ffi::c_void, mem::ManuallyDrop};

use ring::aead::quic::{HeaderProtectionKey, AES_128};

use super::*;

const TAG: usize = 16;

/// engine.h: struct seal
#[repr(C)]
struct Seal {
    start: *mut u8,
    key: *mut c_void,
    user: u64,
    header_len: u32,
    payload_len: u32,
    nonce: [u8; 12],
}

/// engine.h: struct engine_ops
#[repr(C)]
struct Ops {
    load: unsafe extern "C" fn(u32, u32, u32) -> c_int,
    open: unsafe extern "C" fn(u32, u32) -> *mut c_void,
    key: unsafe extern "C" fn(*mut c_void, *const u8) -> *mut c_void,
    key_free: unsafe extern "C" fn(*mut c_void, *mut c_void),
    buffer: unsafe extern "C" fn(*mut c_void, usize) -> *mut u8,
    submit: unsafe extern "C" fn(*mut c_void, *const Seal, u32) -> c_int,
    poll: unsafe extern "C" fn(*mut c_void, *mut u64, *mut u32) -> u32,
}

extern "C" {
    static engine_doca: Ops;
    #[cfg(quic_open_dpdk)]
    static engine_dpdk: Ops;
}

/// One thread's engine context, the buffer it builds its copies in (the engine's, so it must
/// never grow), and its connections' keys
pub struct Engine {
    ops: &'static Ops,
    context: *mut c_void,
    buf: ManuallyDrop<Vec<u8>>,
    depth: usize,
    group: usize,
    /// Built and not yet posted, fewer than `group`
    waiting: Vec<Seal>,
    in_flight: usize,
    done: Vec<u64>,
    /// By the connection's place in the thread's share: its packet key on the engine, and
    /// the key it was made from
    keys: Vec<(*mut c_void, [u8; 16])>,
    hp: Vec<HeaderProtectionKey>,
}

// Handles and pointers of one context, used by one thread at a time
unsafe impl Send for Engine {}

/// Opens a context for each share of `conns`, with room for `depth` seals in flight and for
/// each share's copies of an object, and makes its connections' keys.
pub fn start(conns: &[Conn], share: usize, depth: usize, group: usize, dpdk: bool) -> Vec<Engine> {
    let ops = match dpdk {
        #[cfg(quic_open_dpdk)]
        true => unsafe { &engine_dpdk },
        #[cfg(not(quic_open_dpdk))]
        true => panic!("via=dpdk needs DPDK where this was built"),
        false => unsafe { &engine_doca },
    };
    let contexts = conns.len().div_ceil(share) as u32;
    assert_eq!(unsafe { (ops.load)(contexts, depth as u32, conns.len() as u32) }, 0, "an engine that seals AES-GCM");
    let room = room(share);
    conns
        .chunks(share)
        .enumerate()
        .map(|(i, conns)| {
            let context = unsafe { (ops.open)(i as u32, depth as u32) };
            assert!(!context.is_null(), "an engine context");
            let start = unsafe { (ops.buffer)(context, room) };
            assert!(!start.is_null(), "a buffer the engine can seal in");
            // Never grown nor dropped, so Rust's allocator never sees it
            let buf = ManuallyDrop::new(unsafe { Vec::from_raw_parts(start, 0, room) });
            let keys = conns.iter().map(|c| (key(ops, context, &c.key), c.key)).collect();
            let hp = conns.iter().map(|c| HeaderProtectionKey::new(&AES_128, &c.hp).unwrap()).collect();
            let (waiting, done) = (Vec::with_capacity(group), vec![0; depth]);
            Engine { ops, context, buf, depth, group, waiting, in_flight: 0, done, keys, hp }
        })
        .collect()
}

fn key(ops: &Ops, context: *mut c_void, raw: &[u8; 16]) -> *mut c_void {
    let key = unsafe { (ops.key)(context, raw.as_ptr()) };
    assert!(!key.is_null(), "the engine took a key");
    key
}

/// Writes the object on each connection's stream, builds its copy with
/// offload_build_unsealed, and seals the packets on the engine, `group` posted at a time and
/// up to `depth` in flight, header-protecting each as it completes.
pub fn work(engine: &mut Engine, conns: &mut [Conn], ids: &[server::StreamId], data: &[u8]) -> Work {
    let begin = Instant::now();
    let mut times = [Duration::ZERO; 6];
    let base = engine.buf.as_mut_ptr();
    engine.buf.clear();
    let mut copies = Vec::new();
    // Every packet built: its connection's place in the share and where it is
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
        assert_eq!(engine.buf.as_mut_ptr(), base, "the engine's buffer never moves");
        copies.push(packets.iter().map(|p| p.datagram.clone()).collect::<Vec<_>>());
        for p in packets {
            // RFC 9001 6: a key update moves key and IV one step on. The stack starts one
            // on its own early in a connection, so it can fall inside a copy.
            if p.key_phase != c.phase {
                c.secret = expand::<32>(&c.secret, "quic ku").to_vec();
                (c.key, c.iv, c.phase) = (expand(&c.secret, "quic key"), expand(&c.secret, "quic iv"), !c.phase);
            }
            // The engine's new key: rare, and counted apart. The old one goes once no seal
            // uses it.
            if engine.keys[k].1 != c.key {
                finish(engine, &posted, &mut times);
                let start = Instant::now();
                unsafe { (engine.ops.key_free)(engine.context, engine.keys[k].0) };
                engine.keys[k] = (key(engine.ops, engine.context, &c.key), c.key);
                times[5] += start.elapsed();
            }
            let mut nonce = c.iv;
            for (n, b) in nonce[4..].iter_mut().zip(p.number.to_be_bytes()) {
                *n ^= b;
            }
            engine.waiting.push(Seal {
                start: unsafe { base.add(p.datagram.start) },
                key: engine.keys[k].0,
                user: posted.len() as u64,
                header_len: p.header_len as u32,
                payload_len: (p.datagram.len() - p.header_len - TAG) as u32,
                nonce,
            });
            posted.push((k, p));
            if engine.waiting.len() == engine.group {
                post(engine, &posted, &mut times);
            }
        }
    }
    finish(engine, &posted, &mut times);
    let wall = begin.elapsed();
    let copies = copies.into_iter().map(|copy| copy.into_iter().map(|d| engine.buf[d].to_vec()).collect()).collect();
    Work { times, wall, copies }
}

/// Posts the waiting seals as one group, once there is room for them in flight.
fn post(engine: &mut Engine, posted: &[(usize, server::UnsealedPacket)], times: &mut [Duration; 6]) {
    let n = engine.waiting.len();
    while engine.in_flight + n > engine.depth {
        collect(engine, posted, times);
    }
    let start = Instant::now();
    let submitted = unsafe { (engine.ops.submit)(engine.context, engine.waiting.as_ptr(), n as u32) };
    times[2] += start.elapsed();
    assert_eq!(submitted, 0, "the engine took the seals");
    engine.in_flight += n;
    engine.waiting.clear();
}

/// Posts what waits and collects everything in flight.
fn finish(engine: &mut Engine, posted: &[(usize, server::UnsealedPacket)], times: &mut [Duration; 6]) {
    if !engine.waiting.is_empty() {
        post(engine, posted, times);
    }
    while engine.in_flight > 0 {
        collect(engine, posted, times);
    }
}

/// Takes the seals the engine has finished and header-protects their packets (RFC 9001 5.4).
/// A poll that finds none counts as waiting.
fn collect(engine: &mut Engine, posted: &[(usize, server::UnsealedPacket)], times: &mut [Duration; 6]) {
    let start = Instant::now();
    let mut failed = 0;
    let n = unsafe { (engine.ops.poll)(engine.context, engine.done.as_mut_ptr(), &mut failed) } as usize;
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
