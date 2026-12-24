//! Synthetic group production.

use std::sync::Arc;
use std::time::Duration;

use moq_net::bytes::Bytes;
use moq_net::{Timestamp, frame, group, track};
use tokio::time::{Instant, MissedTickBehavior, sleep_until};

use crate::Shape;
use crate::object;
use crate::stats::{Stats, monotonic_ns};

/// Bytes a paced publisher writes at a time, about one packet's payload.
const PART: usize = 1200;

/// A link that carries one frame after another at a fixed payload rate.
struct Uplink {
    mbps: u64,
    /// When everything sent so far has crossed the link.
    free: Instant,
}

/// Write `frame` to `group`, over `uplink` if there is one.
///
/// A paced frame is stamped with the time it was `due`, so its latency includes waiting
/// for the frames ahead of it and its own time on the uplink.
async fn send(
    group: &mut group::Producer,
    frame: &[u8],
    due: Instant,
    uplink: Option<&mut Uplink>,
) -> anyhow::Result<()> {
    let timestamp = Timestamp::now();
    let Some(uplink) = uplink else {
        group.write_frame(timestamp, object::stamp(frame, monotonic_ns()))?;
        return Ok(());
    };
    let mut frame = object::stamp(frame, monotonic_ns() - due.elapsed().as_nanos() as u64);
    let size = frame.len() as u64;
    let mut writer = group.create_frame(frame::Info { size, timestamp })?;
    uplink.free = uplink.free.max(due);
    while !frame.is_empty() {
        let part = frame.split_to(PART.min(frame.len()));
        uplink.free += Duration::from_nanos(part.len() as u64 * 8000 / uplink.mbps);
        // The timer wakes up to 1 ms late, and the parts due by then follow at once.
        sleep_until(uplink.free).await;
        writer.write(part)?;
    }
    writer.finish()?;
    Ok(())
}

/// Produce frames on one track until the process exits.
///
/// Each group opens with the keyframe describing the shape, then carries
/// `group_size` zeroed frames. Every frame ends with its send time. The loop never returns: a track that stopped
/// producing should still stay published, and the caller holds it open instead.
pub async fn produce(
    shape: Shape,
    mut track: track::Producer,
    stats: Arc<Stats>,
) -> anyhow::Result<()> {
    // An idle track stays published without producing, which is how a run isolates
    // the control plane. Returning a pending future avoids a division by zero below.
    if shape.fps == 0 {
        return std::future::pending::<anyhow::Result<()>>().await;
    }

    // Both frames are fixed for the track apart from the stamp, which each send
    // copies in.
    let keyframe = object::encode(&shape);
    let zeros = Bytes::from(vec![0u8; shape.frame_size as usize]);
    let period = Duration::from_secs_f64(1.0 / shape.fps as f64);
    let mut ticker = tokio::time::interval(period);
    // A stalled tick delays the next frame rather than queueing a burst to catch up,
    // so a scheduling hiccup cannot inflate the offered load.
    ticker.set_missed_tick_behavior(MissedTickBehavior::Delay);
    let mut uplink = shape.uplink_mbps.map(|mbps| Uplink {
        mbps,
        free: Instant::now(),
    });
    if uplink.is_some() {
        // A camera keeps its schedule while a frame crosses the uplink.
        ticker.set_missed_tick_behavior(MissedTickBehavior::Burst);
    }

    loop {
        // The group opens only once its keyframe is due. Opening it before the tick
        // would hold an empty group, and possibly its stream, open for a whole period,
        // which inflates every lifecycle measured from the group's creation.
        let due = ticker.tick().await;
        let mut group = track.append_group()?;
        stats.frame_sent(keyframe.len());
        send(&mut group, &keyframe, due, uplink.as_mut()).await?;

        for _ in 0..shape.group_size {
            let due = ticker.tick().await;
            stats.frame_sent(zeros.len());
            send(&mut group, &zeros, due, uplink.as_mut()).await?;
        }

        group.finish()?;
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use moq_net::{Origin, broadcast};

    /// A keyframe longer than a tick arrives after its time on the uplink, and the frame
    /// behind it waits its turn but keeps the time it was due.
    #[tokio::test]
    async fn an_uplink_delays_frames_by_their_size() {
        let shape = Shape {
            fps: 20,
            frame_size: 10_000,
            keyframe_size: Some(100_000),
            group_size: 1,
            uplink_mbps: Some(10),
        };
        let origin = Origin::random().produce();
        let mut broadcast = origin
            .create_broadcast("test", broadcast::Route::new())
            .unwrap();
        let track = broadcast.create_track(object::TRACK, None).unwrap();
        let mut reader = track.subscribe(None);
        tokio::spawn(produce(shape, track, Arc::new(Stats::new(1))));

        let mut group = reader.recv_group().await.unwrap().unwrap();
        // 80 ms on the link; then due at 50 ms, on the link from 80 to 88 ms.
        let mut sent = Vec::new();
        for (len, latency_ms) in [(100_000, 80), (10_000, 38)] {
            let frame = group.read_frame().await.unwrap().unwrap();
            assert_eq!(frame.payload.len(), len);
            sent.push(object::sent_ns(&frame.payload).unwrap());
            let latency = (monotonic_ns() - sent[sent.len() - 1]) / 1_000_000;
            assert!(
                (latency_ms..latency_ms + 20).contains(&latency),
                "{latency} ms"
            );
        }
        let gap_ms = (sent[1] - sent[0]) / 1_000_000;
        assert!((49..=51).contains(&gap_ms), "{gap_ms} ms");
    }
}
