//! OTA sender: pushes an image to the agent with timeouts and retransmission.
//! (firmware/common/spec/ota_protocol.md)
//!
//! No I/O here. The sender talks to a `Transport`, so the same logic can later
//! run over a file, a pipe, a socket or a UART, and is tested today against a
//! model of the agent with injected frame loss and byte corruption.
//!
//! Stop-and-wait: one frame in flight. Retransmissions reuse the frame's seq,
//! and replies that echo a different seq are stale and ignored.

use crate::header::crc32;
use crate::ota::{encode_frame, DATA_CHUNK, MAX_PAYLOAD, SYNC, TYPE_BEGIN, TYPE_DATA, TYPE_END};

pub const TYPE_ACK: u8 = 0x81;
pub const TYPE_NAK: u8 = 0x82;
pub const NAK_BAD_FRAME: u8 = 1;
pub const NAK_SEQUENCE: u8 = 5;
/// longest frame: 8 header bytes, 256 payload bytes, 4 CRC bytes
pub const MAX_FRAME: usize = MAX_PAYLOAD + 12;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TransportError(pub String);

pub trait Transport {
    fn send(&mut self, bytes: &[u8]) -> Result<(), TransportError>;
    /// Read what has arrived. `Ok(0)` means nothing came within the
    /// transport's own timeout, which is how the sender detects a lost frame.
    fn recv(&mut self, buf: &mut [u8]) -> Result<usize, TransportError>;
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Config {
    /// per frame: the first send plus the retransmissions
    pub max_attempts: u32,
    /// how often an ACK may ask to go back before the sender gives up
    pub max_rewinds: u32,
    /// before every retransmission, send MAX_FRAME zero bytes. A receiver that
    /// is waiting for the rest of a frame whose length field was damaged has no
    /// timeout of its own; the padding completes that frame (it fails its CRC)
    /// and the receiver goes back to hunting for sync. Zero bytes are ignored
    /// while hunting.
    pub resync_pad: bool,
}

impl Default for Config {
    fn default() -> Self {
        Config { max_attempts: 6, max_rewinds: 8, resync_pad: true }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Stage {
    Begin,
    /// the offset of the chunk being sent
    Data(u32),
    End,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum SendError {
    /// empty, or larger than a u32 can describe
    BadImage,
    Transport(String),
    /// every attempt timed out
    NoReply(Stage),
    /// the agent refused with a reason that a retransmission cannot fix
    Nak { stage: Stage, reason: u8 },
    /// an ACK that the protocol does not allow
    BadAck { stage: Stage, next: u32 },
    TooManyRewinds,
    /// END was sent more than once and the last answer said "wrong state".
    /// The first copy probably arrived and its ACK was lost, so the image may
    /// be staged. Resetting the device is safe either way: BL2 verifies the
    /// staged image before booting it.
    EndNotConfirmed,
}

#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct Stats {
    /// frames sent, counting retransmissions (not the resync padding)
    pub frames_sent: u32,
    pub retransmits: u32,
    pub rewinds: u32,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Reply {
    Ack(u32),
    Nak(u8),
}

/// Reassembles reply frames from whatever the transport delivers.
struct ReplyParser {
    buf: Vec<u8>,
}

impl ReplyParser {
    fn new() -> Self {
        ReplyParser { buf: Vec::new() }
    }

    fn push(&mut self, bytes: &[u8]) {
        self.buf.extend_from_slice(bytes);
    }

    /// Partial data is useless after a timeout, and keeping it could make the
    /// parser wait for bytes that never come.
    fn clear(&mut self) {
        self.buf.clear();
    }

    /// The next complete, valid reply as (seq, reply). Garbage is skipped: after
    /// any failed check the parser moves one byte on and hunts for sync again.
    fn pop(&mut self) -> Option<(u16, Reply)> {
        loop {
            match self.buf.iter().position(|&b| b == SYNC[0]) {
                None => {
                    self.buf.clear();
                    return None;
                }
                Some(p) => {
                    self.buf.drain(..p);
                }
            }
            if self.buf.len() < 2 {
                return None;
            }
            if self.buf[1] != SYNC[1] {
                self.buf.remove(0);
                continue;
            }
            if self.buf.len() < 8 {
                return None;
            }
            let len = usize::from(u16::from_le_bytes([self.buf[6], self.buf[7]]));
            if self.buf[3] != 0 || len > MAX_PAYLOAD {
                self.buf.remove(0);
                continue;
            }
            let total = len + 12;
            if self.buf.len() < total {
                return None;
            }
            let crc = u32::from_le_bytes([
                self.buf[total - 4],
                self.buf[total - 3],
                self.buf[total - 2],
                self.buf[total - 1],
            ]);
            if crc != crc32(&self.buf[2..total - 4]) {
                self.buf.remove(0);
                continue;
            }
            let ty = self.buf[2];
            let seq = u16::from_le_bytes([self.buf[4], self.buf[5]]);
            let payload = self.buf[8..8 + len].to_vec();
            self.buf.drain(..total);
            let reply = match (ty, payload.len()) {
                (TYPE_ACK, 4) => {
                    Reply::Ack(u32::from_le_bytes([payload[0], payload[1], payload[2], payload[3]]))
                }
                (TYPE_NAK, 1) => Reply::Nak(payload[0]),
                _ => continue, // a valid frame that is not a reply: skip it
            };
            return Some((seq, reply));
        }
    }
}

fn terr(e: TransportError) -> SendError {
    SendError::Transport(e.0)
}

/// Send one frame and wait for the reply that echoes `seq`. Retransmits on a
/// timeout and on NAK BAD_FRAME. Any other reply is returned, with the number of
/// attempts it took.
fn exchange<T: Transport>(
    t: &mut T,
    rp: &mut ReplyParser,
    cfg: &Config,
    stats: &mut Stats,
    stage: Stage,
    seq: u16,
    frame: &[u8],
) -> Result<(Reply, u32), SendError> {
    let mut buf = [0u8; 64];
    'attempt: for attempt in 0..cfg.max_attempts {
        if attempt > 0 {
            stats.retransmits += 1;
            if cfg.resync_pad {
                t.send(&[0u8; MAX_FRAME]).map_err(terr)?;
            }
        }
        t.send(frame).map_err(terr)?;
        stats.frames_sent += 1;
        loop {
            while let Some((rseq, reply)) = rp.pop() {
                if rseq != seq {
                    continue; // a late answer to an earlier frame
                }
                if reply == Reply::Nak(NAK_BAD_FRAME) {
                    continue 'attempt;
                }
                return Ok((reply, attempt + 1));
            }
            let n = t.recv(&mut buf).map_err(terr)?;
            if n == 0 {
                rp.clear();
                continue 'attempt;
            }
            rp.push(&buf[..n]);
        }
    }
    Err(SendError::NoReply(stage))
}

/// BEGIN, DATA..., END, with stop-and-wait and retransmission.
pub fn send_image<T: Transport>(
    t: &mut T,
    image: &[u8],
    cfg: &Config,
) -> Result<Stats, SendError> {
    let total = u32::try_from(image.len()).map_err(|_| SendError::BadImage)?;
    if image.is_empty() {
        return Err(SendError::BadImage);
    }
    let mut rp = ReplyParser::new();
    let mut stats = Stats::default();
    let mut seq: u16 = 0;

    let frame = encode_frame(TYPE_BEGIN, seq, &total.to_le_bytes());
    match exchange(t, &mut rp, cfg, &mut stats, Stage::Begin, seq, &frame)?.0 {
        Reply::Ack(0) => {}
        Reply::Ack(next) => return Err(SendError::BadAck { stage: Stage::Begin, next }),
        Reply::Nak(reason) => return Err(SendError::Nak { stage: Stage::Begin, reason }),
    }
    seq = seq.wrapping_add(1);

    let mut offset: u32 = 0;
    while (offset as usize) < image.len() {
        let start = offset as usize;
        let end = (start + DATA_CHUNK).min(image.len());
        let end32 = end as u32;
        let mut payload = offset.to_le_bytes().to_vec();
        payload.extend_from_slice(&image[start..end]);
        let frame = encode_frame(TYPE_DATA, seq, &payload);
        let stage = Stage::Data(offset);
        match exchange(t, &mut rp, cfg, &mut stats, stage, seq, &frame)?.0 {
            Reply::Ack(next) if next == end32 => offset = end32,
            Reply::Ack(next) if next < end32 => {
                // the agent is behind what we sent: go back to where it is
                stats.rewinds += 1;
                if stats.rewinds > cfg.max_rewinds {
                    return Err(SendError::TooManyRewinds);
                }
                offset = next;
            }
            Reply::Ack(next) => return Err(SendError::BadAck { stage, next }),
            Reply::Nak(reason) => return Err(SendError::Nak { stage, reason }),
        }
        seq = seq.wrapping_add(1);
    }

    let frame = encode_frame(TYPE_END, seq, &crc32(image).to_le_bytes());
    let (reply, attempts) = exchange(t, &mut rp, cfg, &mut stats, Stage::End, seq, &frame)?;
    match reply {
        Reply::Ack(n) if n == total => Ok(stats),
        Reply::Ack(next) => Err(SendError::BadAck { stage: Stage::End, next }),
        Reply::Nak(NAK_SEQUENCE) if attempts > 1 => Err(SendError::EndNotConfirmed),
        Reply::Nak(reason) => Err(SendError::Nak { stage: Stage::End, reason }),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::header::crc32;
    use crate::ota::image_to_frames;

    const MAX_IMAGE: u32 = 0xE0000;
    const N: usize = 600; // BEGIN, three DATA frames, END

    #[derive(PartialEq, Clone, Copy)]
    enum St {
        Idle,
        Receiving,
        Done,
    }

    /// The agent as ota_protocol.md describes it. `rescan` chooses what the frame
    /// parser does after a bad CRC: false drops the whole frame, true moves one
    /// byte on and hunts again.
    struct ModelAgent {
        rescan: bool,
        buf: Vec<u8>,
        state: St,
        total: u32,
        next: u32,
        image: Vec<u8>,
        staged: bool,
        replies: Vec<Vec<u8>>,
        /// refuse BEGIN with this reason
        begin_nak: Option<u8>,
        /// swallow this many in-order DATA frames and answer with the unchanged
        /// next offset (u32::MAX: always)
        skip_writes: u32,
        /// added to the next offset in DATA replies
        ack_extra: u32,
    }

    impl ModelAgent {
        fn new(rescan: bool) -> Self {
            ModelAgent {
                rescan,
                buf: Vec::new(),
                state: St::Idle,
                total: 0,
                next: 0,
                image: Vec::new(),
                staged: false,
                replies: Vec::new(),
                begin_nak: None,
                skip_writes: 0,
                ack_extra: 0,
            }
        }

        fn ack(&mut self, seq: u16, next: u32) {
            self.replies.push(encode_frame(TYPE_ACK, seq, &next.to_le_bytes()));
        }

        fn nak(&mut self, seq: u16, reason: u8) {
            self.replies.push(encode_frame(TYPE_NAK, seq, &[reason]));
        }

        fn feed(&mut self, bytes: &[u8]) {
            self.buf.extend_from_slice(bytes);
            loop {
                match self.buf.iter().position(|&b| b == SYNC[0]) {
                    None => {
                        self.buf.clear();
                        return;
                    }
                    Some(p) => {
                        self.buf.drain(..p);
                    }
                }
                if self.buf.len() < 2 {
                    return;
                }
                if self.buf[1] != SYNC[1] {
                    self.buf.remove(0);
                    continue;
                }
                if self.buf.len() < 8 {
                    return;
                }
                let len = usize::from(u16::from_le_bytes([self.buf[6], self.buf[7]]));
                if self.buf[3] != 0 || len > MAX_PAYLOAD {
                    self.nak(0, 1);
                    self.buf.remove(0);
                    continue;
                }
                let total = len + 12;
                if self.buf.len() < total {
                    return; // no timeout: it waits for the rest of the frame
                }
                let crc = u32::from_le_bytes([
                    self.buf[total - 4],
                    self.buf[total - 3],
                    self.buf[total - 2],
                    self.buf[total - 1],
                ]);
                if crc != crc32(&self.buf[2..total - 4]) {
                    self.nak(0, 1);
                    if self.rescan {
                        self.buf.remove(0);
                    } else {
                        self.buf.drain(..total);
                    }
                    continue;
                }
                let ty = self.buf[2];
                let seq = u16::from_le_bytes([self.buf[4], self.buf[5]]);
                let payload = self.buf[8..8 + len].to_vec();
                self.buf.drain(..total);
                self.handle(ty, seq, &payload);
            }
        }

        fn handle(&mut self, ty: u8, seq: u16, p: &[u8]) {
            match ty {
                TYPE_BEGIN => {
                    if p.len() != 4 {
                        return self.nak(seq, 10);
                    }
                    if let Some(reason) = self.begin_nak {
                        return self.nak(seq, reason);
                    }
                    let size = u32::from_le_bytes([p[0], p[1], p[2], p[3]]);
                    if size <= 256 || size > MAX_IMAGE {
                        return self.nak(seq, 3);
                    }
                    self.state = St::Receiving;
                    self.total = size;
                    self.next = 0;
                    self.image.clear();
                    self.staged = false;
                    self.ack(seq, 0);
                }
                TYPE_DATA => {
                    if self.state != St::Receiving {
                        return self.nak(seq, 5);
                    }
                    if p.len() < 5 {
                        return self.nak(seq, 10);
                    }
                    let off = u32::from_le_bytes([p[0], p[1], p[2], p[3]]);
                    let data = &p[4..];
                    let end = u64::from(off) + data.len() as u64;
                    if end > u64::from(self.total) {
                        return self.nak(seq, 3);
                    }
                    if off == self.next {
                        if self.skip_writes > 0 {
                            if self.skip_writes != u32::MAX {
                                self.skip_writes -= 1;
                            }
                        } else {
                            self.image.extend_from_slice(data);
                            self.next += data.len() as u32;
                        }
                        let n = self.next + self.ack_extra;
                        self.ack(seq, n);
                    } else if end <= u64::from(self.next) {
                        let n = self.next + self.ack_extra; // a retransmission
                        self.ack(seq, n);
                    } else {
                        self.nak(seq, 6);
                    }
                }
                TYPE_END => {
                    if p.len() != 4 {
                        return self.nak(seq, 10);
                    }
                    if self.state != St::Receiving {
                        return self.nak(seq, 5);
                    }
                    if self.next != self.total {
                        return self.nak(seq, 9);
                    }
                    let want = u32::from_le_bytes([p[0], p[1], p[2], p[3]]);
                    if want != crc32(&self.image) {
                        self.state = St::Idle;
                        return self.nak(seq, 8);
                    }
                    self.state = St::Done;
                    self.staged = true;
                    let total = self.total;
                    self.ack(seq, total);
                }
                _ => self.nak(seq, 2),
            }
        }
    }

    #[derive(Default, Clone, Copy)]
    struct Faults {
        /// index among the frames the sender sends (resync padding not counted)
        drop_send: Option<usize>,
        /// cumulative byte index in those frames, and the bit mask to flip
        corrupt_send: Option<(usize, u8)>,
        drop_reply: Option<usize>,
        corrupt_reply: Option<(usize, u8)>,
        drop_all: bool,
    }

    struct Link {
        agent: ModelAgent,
        faults: Faults,
        sends: usize,
        sent_bytes: usize,
        reply_frames: usize,
        reply_bytes: usize,
        inbox: Vec<u8>,
    }

    impl Link {
        fn new(rescan: bool, faults: Faults) -> Self {
            Link {
                agent: ModelAgent::new(rescan),
                faults,
                sends: 0,
                sent_bytes: 0,
                reply_frames: 0,
                reply_bytes: 0,
                inbox: Vec::new(),
            }
        }
    }

    impl Transport for Link {
        fn send(&mut self, bytes: &[u8]) -> Result<(), TransportError> {
            let mut data = bytes.to_vec();
            if !bytes.iter().all(|&b| b == 0) {
                let idx = self.sends;
                self.sends += 1;
                let base = self.sent_bytes;
                self.sent_bytes += data.len();
                if let Some((k, mask)) = self.faults.corrupt_send {
                    if k >= base && k < base + data.len() {
                        data[k - base] ^= mask;
                    }
                }
                if self.faults.drop_all || self.faults.drop_send == Some(idx) {
                    return Ok(());
                }
            }
            self.agent.feed(&data);
            for mut f in std::mem::take(&mut self.agent.replies) {
                let idx = self.reply_frames;
                self.reply_frames += 1;
                let base = self.reply_bytes;
                self.reply_bytes += f.len();
                if let Some((k, mask)) = self.faults.corrupt_reply {
                    if k >= base && k < base + f.len() {
                        f[k - base] ^= mask;
                    }
                }
                if self.faults.drop_reply == Some(idx) {
                    continue;
                }
                self.inbox.extend_from_slice(&f);
            }
            Ok(())
        }

        fn recv(&mut self, buf: &mut [u8]) -> Result<usize, TransportError> {
            let n = self.inbox.len().min(buf.len());
            buf[..n].copy_from_slice(&self.inbox[..n]);
            self.inbox.drain(..n);
            Ok(n)
        }
    }

    fn test_image(n: usize) -> Vec<u8> {
        (0..n).map(|i| ((i * 7 + 3) % 251) as u8).collect()
    }

    fn assert_staged(link: &Link, image: &[u8], ctx: &str) {
        assert_eq!(link.agent.image, image, "{ctx}: staged bytes differ");
        assert!(link.agent.staged, "{ctx}: image not marked staged");
    }

    #[test]
    fn clean_transfer() {
        let image = test_image(N);
        let mut link = Link::new(true, Faults::default());
        let stats = send_image(&mut link, &image, &Config::default()).unwrap();
        assert_eq!(stats, Stats { frames_sent: 5, retransmits: 0, rewinds: 0 });
        assert_staged(&link, &image, "clean");
    }

    #[test]
    fn every_lost_frame_is_retransmitted() {
        let image = test_image(N);
        for k in 0..5 {
            let faults = Faults { drop_send: Some(k), ..Faults::default() };
            let mut link = Link::new(true, faults);
            let stats = send_image(&mut link, &image, &Config::default())
                .unwrap_or_else(|e| panic!("frame {k} lost: {e:?}"));
            assert_eq!(stats.retransmits, 1, "frame {k} lost");
            assert_staged(&link, &image, &format!("frame {k} lost"));
        }
    }

    #[test]
    fn every_lost_reply_is_recovered_except_the_last() {
        let image = test_image(N);
        for k in 0..4 {
            let faults = Faults { drop_reply: Some(k), ..Faults::default() };
            let mut link = Link::new(true, faults);
            let stats = send_image(&mut link, &image, &Config::default())
                .unwrap_or_else(|e| panic!("reply {k} lost: {e:?}"));
            assert_eq!(stats.retransmits, 1, "reply {k} lost");
            assert_staged(&link, &image, &format!("reply {k} lost"));
        }
        // the ACK of END is lost: the retransmitted END meets an agent that is
        // already done, so the sender can only say that it is not sure
        let faults = Faults { drop_reply: Some(4), ..Faults::default() };
        let mut link = Link::new(true, faults);
        assert_eq!(
            send_image(&mut link, &image, &Config::default()),
            Err(SendError::EndNotConfirmed)
        );
        assert_staged(&link, &image, "END reply lost");
    }

    fn corruption_sweep(rescan: bool) {
        let image = test_image(N);
        let n = image_to_frames(&image).len();
        for k in 0..n {
            for mask in [0x01u8, 0xFF] {
                let faults = Faults { corrupt_send: Some((k, mask)), ..Faults::default() };
                let mut link = Link::new(rescan, faults);
                let r = send_image(&mut link, &image, &Config::default());
                let ctx = format!("byte {k}, mask {mask:#04x}, rescan {rescan}");
                assert!(r.is_ok(), "{ctx}: {r:?}");
                assert_staged(&link, &image, &ctx);
            }
        }
    }

    #[test]
    fn single_byte_corruption_of_the_stream_is_recovered() {
        corruption_sweep(false);
        corruption_sweep(true);
    }

    #[test]
    fn single_byte_corruption_of_replies() {
        let image = test_image(N);
        // five replies of 16 bytes each; the last one answers END
        for k in 0..80 {
            for mask in [0x01u8, 0xFF] {
                let faults = Faults { corrupt_reply: Some((k, mask)), ..Faults::default() };
                let mut link = Link::new(true, faults);
                let r = send_image(&mut link, &image, &Config::default());
                let ctx = format!("reply byte {k}, mask {mask:#04x}");
                if k < 64 {
                    assert!(r.is_ok(), "{ctx}: {r:?}");
                } else {
                    assert_eq!(r, Err(SendError::EndNotConfirmed), "{ctx}");
                }
                assert_staged(&link, &image, &ctx);
            }
        }
    }

    #[test]
    fn fatal_nak_is_not_retried() {
        let image = test_image(N);
        let mut link = Link::new(true, Faults::default());
        link.agent.begin_nak = Some(4);
        assert_eq!(
            send_image(&mut link, &image, &Config::default()),
            Err(SendError::Nak { stage: Stage::Begin, reason: 4 })
        );
        assert_eq!(link.sends, 1);
    }

    #[test]
    fn gives_up_after_max_attempts() {
        let image = test_image(N);
        let faults = Faults { drop_all: true, ..Faults::default() };
        let mut link = Link::new(true, faults);
        assert_eq!(
            send_image(&mut link, &image, &Config::default()),
            Err(SendError::NoReply(Stage::Begin))
        );
        assert_eq!(link.sends, Config::default().max_attempts as usize);
    }

    #[test]
    fn rewinds_when_the_agent_is_behind() {
        let image = test_image(N);
        let mut link = Link::new(true, Faults::default());
        link.agent.skip_writes = 1;
        let stats = send_image(&mut link, &image, &Config::default()).unwrap();
        assert_eq!(stats.rewinds, 1);
        assert_eq!(stats.frames_sent, 6); // one DATA frame was needed twice
        assert_staged(&link, &image, "rewind");
    }

    #[test]
    fn rewinds_are_bounded() {
        let image = test_image(N);
        let mut link = Link::new(true, Faults::default());
        link.agent.skip_writes = u32::MAX;
        assert_eq!(
            send_image(&mut link, &image, &Config::default()),
            Err(SendError::TooManyRewinds)
        );
    }

    #[test]
    fn ack_beyond_the_chunk_is_a_protocol_error() {
        let image = test_image(N);
        let mut link = Link::new(true, Faults::default());
        link.agent.ack_extra = 1;
        assert_eq!(
            send_image(&mut link, &image, &Config::default()),
            Err(SendError::BadAck { stage: Stage::Data(0), next: 253 })
        );
    }

    #[test]
    fn a_stalled_parser_needs_the_resync_pad() {
        let image = test_image(N);
        // BEGIN's length field 4 becomes 132: the agent waits for 144 bytes
        let faults = Faults { corrupt_send: Some((6, 0x80)), ..Faults::default() };
        for rescan in [false, true] {
            let mut link = Link::new(rescan, faults);
            let cfg = Config { resync_pad: false, ..Config::default() };
            assert_eq!(
                send_image(&mut link, &image, &cfg),
                Err(SendError::NoReply(Stage::Begin)),
                "rescan {rescan}: without padding the agent never recovers"
            );

            let mut link = Link::new(rescan, faults);
            let r = send_image(&mut link, &image, &Config::default());
            assert!(r.is_ok(), "rescan {rescan}: {r:?}");
            assert_staged(&link, &image, "with padding");
        }
    }

    #[test]
    fn reply_parser_resyncs_and_reassembles() {
        let good = encode_frame(TYPE_ACK, 7, &5u32.to_le_bytes());
        let mut bad = encode_frame(TYPE_ACK, 8, &6u32.to_le_bytes());
        bad[9] ^= 1;
        let mut p = ReplyParser::new();
        p.push(&[0x00, 0xC3, 0x11]); // noise, including a lone sync byte
        p.push(&bad);
        p.push(&good[..5]);
        assert_eq!(p.pop(), None);
        p.push(&good[5..]);
        assert_eq!(p.pop(), Some((7, Reply::Ack(5))));
        assert_eq!(p.pop(), None);
    }
}
