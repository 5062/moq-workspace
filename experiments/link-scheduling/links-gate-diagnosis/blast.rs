use super::*;
use crate::EcnCodepoint;
use rand::{RngExt, SeedableRng, rngs::StdRng};
use crate::congestion::BbrConfig;
use std::cmp::Reverse;
use std::collections::{BTreeMap, BinaryHeap, VecDeque};
use std::sync::Arc;

/// One relay-to-subscriber connection over a slow link: objects 30 times a second in one
/// stream a group, first sent with `offload_build` (`pool`) or by `poll_transmit`.
/// Returns (datagrams, those under 60 bytes, most datagrams at one instant).
fn run(pool: bool, mbps: f64, ack_loss: f64, limit: usize, loss: f64, late: f64, seconds: u64, seed: u64) -> (u64, u64, u64) {
    let mut server = server_config();
    let mut t = TransportConfig::default();
    t.congestion_controller_factory(Arc::new(BbrConfig::default()));
    server.transport = Arc::new(t);
    let mut pair = Pair::new(Default::default(), server);
    pair.latency = Duration::from_micros(100);
    let (client_ch, server_ch) = pair.connect();
    let start = pair.time;
    let mut rng = StdRng::seed_from_u64(seed);
    let addr = (pair.client.addr, pair.server.addr);
    // (time, order, to the server, packet)
    let mut net: BinaryHeap<Reverse<(Instant, u64, bool, Vec<u8>)>> = BinaryHeap::new();
    let (mut order, mut link_free, mut queue) = (0u64, start, VecDeque::<Instant>::new());
    let (mut now, mut next_object, mut object) = (start, start, 0u64);
    let mut rest: VecDeque<(StreamId, Vec<u8>, bool)> = VecDeque::new();
    let mut stream = None;
    let (mut sent, mut small, mut most, mut link_drops, mut reported) = (0u64, 0u64, 0u64, 0u64, 0);
    let mut buf = Vec::new();
    let mut open: Vec<StreamId> = Vec::new();
    while now < start + Duration::from_secs(seconds) {
        let mut out: Vec<Vec<u8>> = Vec::new();
        let mut drive = false;
        {
            let conn = pair.server_conn_mut(server_ch);
            if conn.poll_timeout().is_some_and(|t| t <= now) {
                conn.handle_timeout(now);
                drive = true;
            }
        }
        while net.peek().is_some_and(|Reverse(x)| x.0 <= now) {
            let Reverse((_, _, to_server, data)) = net.pop().unwrap();
            let (end, from, ch) = match to_server {
                true => (&mut pair.server, addr.0, server_ch),
                false => (&mut pair.client, addr.1, client_ch),
            };
            let mut resp = Vec::new();
            if let Some(DatagramEvent::ConnectionEvent(_, e)) =
                end.endpoint.handle(now, from, None, Some(EcnCodepoint::Ect0), data[..].into(), &mut resp)
            {
                end.connections.get_mut(&ch).unwrap().handle_event(e);
            }
            drive |= to_server;
        }
        if now >= next_object {
            let key = object % 30 == 0;
            if key {
                if let Some(s) = stream.take() {
                    match rest.iter_mut().rev().find(|r| r.0 == s) {
                        Some(r) => r.2 = true,
                        None => { let _ = pair.server_conn_mut(server_ch).send_stream(s).finish(); drive = true; }
                    }
                }
                stream = pair.server_conn_mut(server_ch).streams().open(Dir::Uni);
            }
            if let Some(s) = stream {
                let data = vec![7u8; if key { 126_030 } else { 12_603 }];
                let conn = pair.server_conn_mut(server_ch);
                if rest.iter().any(|r| r.0 == s) {
                    rest.push_back((s, data, false));
                } else {
                    let n = conn.send_stream(s).write(&data).unwrap_or(0);
                    if n < data.len() { rest.push_back((s, data[n..].to_vec(), false)); }
                    if pool {
                        let deadline = conn.poll_timeout();
                        buf.clear();
                        let before = conn.stats();
                        let unsent = conn.streams.unsent_state(s);
                        for r in conn.offload_build(now, s, &mut buf) { out.push(buf[r].to_vec()); }
                        if out.len() > 200 && reported < 2 {
                            reported += 1;
                            println!("  at {:?}: offload_build gave {} datagrams, wrote {n} of {}, stream (offset, unsent, retransmits) before {unsent:?} after {:?}, sizes {:?}, first {:?}\n  before {:?}\n  after {:?}", now - start, out.len(), data.len(), conn.streams.unsent_state(s),
                                out.iter().map(|p| p.len()).fold(BTreeMap::<usize, usize>::new(), |mut m, l| { *m.entry(l).or_default() += 1; m }),
                                out.iter().take(8).map(|p| p.len()).collect::<Vec<_>>(), before, conn.stats());
                        }
                        drive |= conn.has_unsent(s) || conn.poll_timeout().is_some_and(|t| deadline.is_none_or(|d| t < d));
                    } else { drive = true; }
                }
            }
            object += 1;
            next_object += Duration::from_micros(33_333);
        }
        let conn = pair.server_conn_mut(server_ch);
        while let Some(r) = rest.front_mut() {
            let n = conn.send_stream(r.0).write(&r.1).unwrap_or(0);
            drive |= n > 0;
            r.1.drain(..n);
            if !r.1.is_empty() { break; }
            if r.2 { let _ = conn.send_stream(r.0).finish(); }
            rest.pop_front();
        }
        while conn.poll().is_some() {}
        if drive {
            let before = conn.stats();
            let first = out.len();
            let mut spins = 0;
            loop {
                buf.clear();
                let Some(t) = conn.poll_transmit(now, 10, &mut buf) else { break };
                for p in buf[..t.size].chunks(t.segment_size.unwrap_or(t.size)) { out.push(p.to_vec()); }
                spins += 1;
                if spins > 200_000 { break; }
            }
            let empties = out[first..].iter().filter(|p| p.len() < 60).count();
            if empties > 100 && reported < 3 {
                reported += 1;
                let after = conn.stats();
                println!("  at {:?}: {} datagrams at once, {} under 60 bytes, sizes {:?}\n    frames before {:?}\n    frames after  {:?}\n    path {:?}", now - start, out.len() - first, empties,
                    out[first..].iter().map(|p| p.len()).fold(BTreeMap::<usize, usize>::new(), |mut m, l| { *m.entry(l).or_default() += 1; m }), before.frame_tx, after.frame_tx, after.path);
            }
        }
        most = most.max(out.len() as u64);
        sent += out.len() as u64;
        for p in out {
            small += (p.len() < 60) as u64;
            while queue.front().is_some_and(|t| *t <= now) { queue.pop_front(); }
            if mbps > 0.0 {
                if queue.len() >= limit || rng.random::<f64>() < loss { link_drops += 1; continue; }
                link_free = link_free.max(now) + Duration::from_secs_f64((p.len() + 42) as f64 * 8.0 / mbps / 1e6);
                queue.push_back(link_free);
            } else { link_free = link_free.max(now); }
            order += 1;
            let late = if rng.random::<f64>() < late { rng.random_range(0..3000) } else { 0 };
            net.push(Reverse((link_free + Duration::from_micros(100 + late), order, false, p)));
        }
        // The subscriber reads everything and answers
        let conn = pair.client_conn_mut(client_ch);
        if conn.poll_timeout().is_some_and(|t| t <= now) { conn.handle_timeout(now); }
        while conn.poll().is_some() {}
        while let Some(s) = conn.streams().accept(Dir::Uni) { open.push(s); }
        open.retain(|&s| {
            let mut r = conn.recv_stream(s);
            let Ok(mut c) = r.read(true) else { return false };
            loop {
                match c.next(usize::MAX) {
                    Ok(Some(_)) => {}
                    Ok(None) => { let _ = c.finalize(); return false; }
                    Err(_) => { let _ = c.finalize(); return true; }
                }
            }
        });
        loop {
            buf.clear();
            let Some(t) = conn.poll_transmit(now, 1, &mut buf) else { break };
            if rng.random::<f64>() < ack_loss { continue; }
            order += 1;
            net.push(Reverse((now + Duration::from_micros(100), order, true, buf[..t.size].to_vec())));
        }
        let mut next = next_object;
        for t in [pair.server_conn_mut(server_ch).poll_timeout(), pair.client_conn_mut(client_ch).poll_timeout(), net.peek().map(|Reverse(x)| x.0)].into_iter().flatten() { next = next.min(t); }
        now = next.max(now + Duration::from_micros(1));
    }
    let stats = pair.server_conn_mut(server_ch).stats();
    println!("pool {pool} {mbps} Mbps ack loss {ack_loss} queue {limit} loss {loss} late {late} seed {seed}: {sent} datagrams, {small} under 60 bytes, most at once {most}, link drops {link_drops}, lost {}, objects {object}, waiting {}", stats.path.lost_packets, rest.len());
    (sent, small, most)
}

#[test]
fn blast() {
    std::thread::scope(|s| {
        for pool in [true, false] {
            for (mbps, ack_loss, limit, loss, late) in [
                (10.0, 0.0, 60, 0.0, 0.0), (10.0, 0.1, 60, 0.0, 0.0), (10.0, 0.3, 60, 0.0, 0.0),
                (10.0, 0.0, 100, 0.01, 0.0), (100.0, 0.1, 60, 0.0, 0.01), (10.0, 0.1, 60, 0.01, 0.01),
                (4.0, 0.1, 100, 0.0, 0.0),
                (4.0, 0.1, 100, 0.005, 0.01),
            ] {
                s.spawn(move || {
                    let r: Vec<_> = (0..12).map(|seed| run(pool, mbps, ack_loss, limit, loss, late, 100, seed)).collect();
                    println!("== pool {pool}, {mbps} Mbps, ack loss {ack_loss}, queue {limit}, loss {loss}, late {late}: sent {}, small {}, most at once {}",
                        r.iter().map(|x| x.0).sum::<u64>(), r.iter().map(|x| x.1).sum::<u64>(), r.iter().map(|x| x.2).max().unwrap());
                });
            }
        }
    });
}
