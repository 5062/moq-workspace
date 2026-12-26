//! Does an unmodified QUIC stack accept packets the BlueField-3 DPA builds, does the sending
//! stack keep its connections when it did not send them, and can one sender serve several
//! connections with the same data?
//!
//! Several clients (quinn-proto from crates.io) and as many servers (the workspace's fork,
//! which has `Connection::offload_stream`) shake hands in this process, datagrams passed in
//! memory. Then, three times, every server writes the same object on a stream of its own and
//! hands the first transmission to one outside sender that stays up: it reserves the packet
//! numbers and records the packets as sent, but builds none of them. Each server's
//! header-protection key and its client's connection ID go to the sender once; a stream's ID,
//! its packet numbers and the 1-RTT key and IV they go under when it is written, because
//! those differ by connection and change: the first connection has had a stream already, the
//! last one's client updates the keys before the second object, and any server may at a
//! point of its own choosing. With `mmo_bench ... quic` (see ../quic-open.sh) a DPA thread
//! seals and sends the packets, their headers already protected, connection after connection
//! from the one copy of the data, and they arrive on a UDP socket here, from the address the
//! clients know their servers by. With `soft` this program seals them itself, so the stack side can be
//! tested off the card. Either way a client's acknowledgements go back to its server, and
//! whatever the server sends in answer goes to the client.
//!
//! Passes if every client's application reads every object whole and every server sees all
//! of it acknowledged. `drop=N` withholds the Nth datagram from its client: that server then
//! has to find it lost and resend its bytes itself.
//!
//! With `stack` nothing is handed over: the servers send the objects themselves, in memory.
//! That is the comparison for the last line of output, the Arm time the servers' stacks took
//! per copy.
//!
//! With `arm` each server builds and seals its object's first transmission itself with
//! `Connection::offload_build` (one STREAM frame a packet, no ACK frames), on `threads=N`
//! threads that share the connections out between them and write the object on their
//! connections' streams first, and the datagrams go to the clients in memory. It reports the
//! time those calls took per packet on a thread, and how many packets a second all the
//! threads wrote and built together.
//!
//! With `engine` the threads build the packets with `Connection::offload_build_unsealed`
//! instead, and seal them on the BlueField-3's AES-GCM engine, through DOCA (engine.c) or with
//! `via=dpdk` DPDK's crypto interface (dpdk.c): each thread has an engine context of its own,
//! posts its seals `group=N` at a time, keeps up to `depth=N` in flight (at most 256 with DOCA)
//! across its connections' copies, and header-protects each packet as its seal completes. It
//! reports the Arm time per packet that takes, without the time spent polling an engine with
//! nothing done, and each thread's time per copy. Only where DOCA's headers were at build time:
//! on the card. DPDK needs hugepages and the capabilities in ../gcm-sweep.sh.
//!
//! With `stack`, `arm` or `engine`, `warm=N` sends N objects before the three that are timed.
//! A server updates its keys once within its first 1,000 packets, and giving an engine a new
//! key takes tens of microseconds: warmed past that, the times hold no such update.
//!
//! With `far=IP:PORT` the subscribers are not all at one address: the copy for connection i,
//! when i is odd, is to go to IP, port PORT + i, on another machine. Something there has to
//! send each datagram on to LOCAL_IP:4443 from the port it came to (../reflect.py); the
//! clients stay here. A datagram that comes from another address than its connection's fails
//! the run.
//!
//! With `remote` the clients are not in this process at all: the servers listen on
//! LOCAL_IP:4443 and take the first N clients that connect there, handshake, acknowledgements
//! and their own retransmissions over that socket, and the sender's packets go straight to
//! each client's address, from this one. The clients are this program again, on any machine:
//! `client SERVER_IP`, with a socket each on its LOCAL_IP. They read every stream, the last
//! one updates its keys once it has an object, and they pass if each has read every object
//! whole by the time its server closes the connection. `drop=N` is then the clients' to act
//! on (the Nth of the objects' datagrams over all of them); given here too, it says that one
//! object of one connection is to lose a packet, and none otherwise.
//!
//! Usage: quic-open LOCAL_IP [conns=N] [drop=N] [warm=N] [far=IP:PORT] [remote] (soft | stack | arm [threads=N] | engine [threads=N] [depth=N] [group=N] [via=dpdk] | SENDER [ARG...])
//!        quic-open LOCAL_IP [conns=N] [drop=N] client SERVER_IP
//! SENDER gets one more argument, the address the clients know their servers by, and then
//! three per connection: header-protection key and connection ID in hex, and the address its
//! packets go to. Once it has printed "ready" it gets, per object, a line on its standard input per
//! connection, the moment the servers have reserved the packets: connection, stream ID, key
//! phase, key, IV, then the packet numbers, comma-separated; and then a line "flush", which
//! it answers with a line of its own once all of them are out.
#![allow(deprecated)] // rustls 0.23 deprecates the ring provider for lacking post-quantum key exchange

use std::{
    env,
    io::{BufRead, BufReader, Write},
    net::{IpAddr, SocketAddr, UdpSocket},
    os::fd::AsRawFd,
    process::{exit, Command, Stdio},
    sync::{
        atomic::{AtomicUsize, Ordering},
        mpsc, Arc, Mutex,
    },
    thread::{self, sleep},
    time::{Duration, Instant},
};

use bytes::BytesMut;
use ring::{aead, hkdf};
use rustls::client::danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier};
use rustls::pki_types::{CertificateDer, PrivateKeyDer, PrivatePkcs8KeyDer, ServerName, UnixTime};

const OBJECTS: usize = 3;
const MOST: usize = 64; // packets in an object, at most. mmo_wire.h: DEPTH
const STREAM_HDR: usize = 17; // the sender's STREAM frame header: type, 8 B stream ID, 8 B offset
const FRAME_DATA: usize = 1200 - STREAM_HDR; // BENCH_PLAIN less the STREAM frame header
const CID_LEN: usize = 11; // with flags and a 4 B packet number: the sender's 16 B header
const OVERHEAD: usize = 1 + CID_LEN + 4 + STREAM_HDR + 16; // header, frame header and tag around the data
/// An object's length, bytes=N: 64 full frames unless said otherwise.
static BYTES: AtomicUsize = AtomicUsize::new(MOST * FRAME_DATA);

fn bytes() -> usize {
    BYTES.load(Ordering::Relaxed)
}

/// How many packets an object takes: full frames, and a last one with the rest.
fn packets() -> usize {
    bytes().div_ceil(FRAME_DATA)
}

/// The data in an object's last packet.
fn last() -> usize {
    bytes() - (packets() - 1) * FRAME_DATA
}

/// One end of the connection, on either quinn-proto: its endpoint, its connection, and the
/// address the other end knows it by.
macro_rules! side {
    ($name:ident, $proto:ident) => {
        mod $name {
            use super::*;
            pub use $proto::*;

            pub struct Side {
                pub ep: Endpoint,
                pub conn: Option<(ConnectionHandle, Connection)>,
                pub addr: SocketAddr,
                /// Time spent in the stack: sending (building and sealing packets, or finding
                /// there is nothing to send), and taking datagrams and timeouts.
                #[allow(dead_code)] // only the servers' are reported
                pub busy: [Duration; 2],
                /// Whether something happened that can leave a packet to send. Without it the
                /// stack is not asked: an event loop would not, and every call counts as busy.
                pub stir: bool,
            }

            impl Side {
                pub fn receive(&mut self, from: SocketAddr, datagram: &[u8]) {
                    let (now, mut buf) = (Instant::now(), Vec::new());
                    match self.ep.handle(now, from, None, None, BytesMut::from(datagram), &mut buf) {
                        Some(DatagramEvent::ConnectionEvent(_, event)) => self.conn().handle_event(event),
                        Some(DatagramEvent::NewConnection(incoming)) => {
                            let accepted = self.ep.accept(incoming, now, &mut buf, None);
                            self.conn = Some(accepted.map_err(|e| e.cause).expect("the server accepts"));
                        }
                        Some(DatagramEvent::Response(_)) | None => {}
                    }
                    self.endpoint_events();
                    self.stir = true;
                    self.busy[1] += now.elapsed();
                }

                pub fn transmit(&mut self) -> Option<Vec<u8>> {
                    let (now, mut buf) = (Instant::now(), Vec::new());
                    let (_, conn) = self.conn.as_mut().filter(|_| self.stir)?;
                    let transmit = conn.poll_transmit(now, 1, &mut buf);
                    self.stir = transmit.is_some();
                    self.busy[0] += now.elapsed();
                    buf.truncate(transmit?.size);
                    Some(buf)
                }

                /// Lets the stack act on a timer that has run out, if one has.
                pub fn timeout(&mut self) {
                    let now = Instant::now();
                    let (_, conn) = self.conn.as_mut().expect("a connection");
                    if conn.poll_timeout().map_or(true, |at| at > now) {
                        return;
                    }
                    conn.handle_timeout(now);
                    self.endpoint_events();
                    self.stir = true;
                    self.busy[1] += now.elapsed();
                }

                fn endpoint_events(&mut self) {
                    let (handle, conn) = self.conn.as_mut().expect("a connection");
                    while let Some(event) = conn.poll_endpoint_events() {
                        if let Some(event) = self.ep.handle_event(*handle, event) {
                            conn.handle_event(event);
                        }
                    }
                }

                /// The connection, for the application: what it does there can ask for a packet.
                pub fn conn(&mut self) -> &mut Connection {
                    self.stir = true;
                    &mut self.conn.as_mut().expect("a connection").1
                }

                pub fn events(&mut self) -> Vec<Event> {
                    let (_, conn) = self.conn.as_mut().expect("a connection");
                    std::iter::from_fn(|| conn.poll()).collect()
                }
            }
        }
    };
}
side!(client, quinn_proto);
side!(server, server_proto);

/// Carries datagrams both ways until neither side has one to send. Returns the last
/// datagram from the server that starts with a short header.
fn exchange(client: &mut client::Side, server: &mut server::Side) -> Option<Vec<u8>> {
    let mut last = None;
    loop {
        let mut moved = false;
        while let Some(d) = client.transmit() {
            server.receive(client.addr, &d);
            moved = true;
        }
        while let Some(d) = server.transmit() {
            client.receive(server.addr, &d);
            if d[0] & 0x80 == 0 {
                last = Some(d);
            }
            moved = true;
        }
        if !moved {
            return last;
        }
    }
}

#[derive(Debug, Default)]
struct ServerSecret(Mutex<Option<Vec<u8>>>);

impl rustls::KeyLog for ServerSecret {
    fn log(&self, label: &str, _client_random: &[u8], secret: &[u8]) {
        if label == "SERVER_TRAFFIC_SECRET_0" {
            *self.0.lock().unwrap() = Some(secret.to_vec());
        }
    }
}

/// HKDF-Expand-Label (RFC 8446 7.1) with SHA-256 and an empty context, as RFC 9001 5.1 uses it.
fn expand<const N: usize>(secret: &[u8], label: &str) -> [u8; N] {
    struct Len(usize);
    impl hkdf::KeyType for Len {
        fn len(&self) -> usize {
            self.0
        }
    }
    let label = [b"tls13 ", label.as_bytes()].concat();
    let info = [&(N as u16).to_be_bytes()[..], &[label.len() as u8], &label, &[0]];
    let mut out = [0; N];
    let prk = hkdf::Prk::new_less_safe(hkdf::HKDF_SHA256, secret);
    prk.expand(&info, Len(N)).unwrap().fill(&mut out).unwrap();
    out
}

/// What the sender on the card builds for one packet (mmo_bench.c, mmo_dev.c), in software:
/// short header, one STREAM frame, RFC 9001 packet and header protection. As there, the header
/// protection comes from the frame header alone, before any data.
fn seal(key: &[u8; 16], iv: &[u8; 12], hp: &[u8; 16], cid: &[u8], stream: u64, packet: &server::OffloadedPacket) -> Vec<u8> {
    let mut d = vec![0x43 | (packet.key_phase as u8) << 2]; // short header, 4 B packet number
    d.extend_from_slice(cid);
    d.extend_from_slice(&(packet.number as u32).to_be_bytes());
    let header = d.len();
    d.push(0x0c | packet.fin as u8); // no length: the frame ends with the packet
    d.extend_from_slice(&(3 << 62 | stream).to_be_bytes());
    d.extend_from_slice(&(3 << 62 | packet.offsets.start).to_be_bytes());
    let known: [u8; 16] = d[header..header + 16].try_into().unwrap();
    d.extend(packet.offsets.clone().map(|i| (i % 251) as u8));

    let mut nonce = *iv;
    for (n, b) in nonce[4..].iter_mut().zip(packet.number.to_be_bytes()) {
        *n ^= b;
    }
    let key = aead::LessSafeKey::new(aead::UnboundKey::new(&aead::AES_128_GCM, key).unwrap());
    // GCM is a counter mode: the first 16 bytes of ciphertext, which are the sample, need only
    // the first 16 of plaintext. This tag is dropped, and nothing sealed here is sent.
    let mut sample = known;
    let _ = key.seal_in_place_separate_tag(aead::Nonce::assume_unique_for_key(nonce), aead::Aad::empty(), &mut sample).unwrap();
    let hp = aead::quic::HeaderProtectionKey::new(&aead::quic::AES_128, hp).unwrap();
    let mask = hp.new_mask(&sample).unwrap();
    let (aad, payload) = d.split_at_mut(header);
    let nonce = aead::Nonce::assume_unique_for_key(nonce);
    let tag = key.seal_in_place_separate_tag(nonce, aead::Aad::from(&*aad), payload).unwrap();
    d.extend_from_slice(tag.as_ref());
    d[0] ^= mask[0] & 0x1f;
    for i in 0..4 {
        d[header - 4 + i] ^= mask[1 + i];
    }
    d
}

/// The packet number of one of the sender's datagrams: header protection off its 4 bytes
/// (RFC 9001 5.4), with the key that lasts the connection.
fn packet_number(hp: &[u8; 16], datagram: &[u8]) -> u32 {
    let hp = aead::quic::HeaderProtectionKey::new(&aead::quic::AES_128, hp).unwrap();
    let mask = hp.new_mask(&datagram[5 + CID_LEN..21 + CID_LEN]).unwrap();
    u32::from_be_bytes([1, 2, 3, 4].map(|j| datagram[CID_LEN + j] ^ mask[j]))
}

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

/// One connection: both ends, or with `remote` the server's, and what the sender needs to
/// build the server's packets.
struct Conn {
    client: Option<client::Side>,
    server: server::Side,
    cid: Vec<u8>, // the client's: a short header is flags, then the receiver's connection ID
    hp: [u8; 16], // lasts the connection
    secret: Vec<u8>, // key and IV change with the key phase
    key: [u8; 16],
    iv: [u8; 12],
    phase: bool,
    far: Option<SocketAddr>, // where the sender is to send its packets, if not to this process
}

impl Conn {
    /// After the handshake; `last` is a 1-RTT datagram the server sent.
    fn new(client: Option<client::Side>, server: server::Side, secret: &ServerSecret, last: &[u8]) -> Conn {
        let secret = secret.0.lock().unwrap().clone().expect("the server's traffic secret");
        Conn {
            client,
            server,
            cid: last[1..1 + CID_LEN].to_vec(),
            hp: expand(&secret, "quic hp"),
            key: expand(&secret, "quic key"),
            iv: expand(&secret, "quic iv"),
            secret,
            phase: false,
            far: None,
        }
    }
}

/// For clients whose server made its certificate on another machine: any certificate will
/// do. What is tested is the packets, not who the server is.
#[derive(Debug)]
struct AnyServer(Arc<rustls::crypto::CryptoProvider>);

impl ServerCertVerifier for AnyServer {
    fn verify_server_cert(
        &self,
        _: &CertificateDer<'_>,
        _: &[CertificateDer<'_>],
        _: &ServerName<'_>,
        _: &[u8],
        _: UnixTime,
    ) -> Result<ServerCertVerified, rustls::Error> {
        Ok(ServerCertVerified::assertion())
    }

    fn verify_tls12_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &rustls::DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls12_signature(message, cert, dss, &self.0.signature_verification_algorithms)
    }

    fn verify_tls13_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &rustls::DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls13_signature(message, cert, dss, &self.0.signature_verification_algorithms)
    }

    fn supported_verify_schemes(&self) -> Vec<rustls::SignatureScheme> {
        self.0.signature_verification_algorithms.supported_schemes()
    }
}

/// A server of its own, yet to be connected to: its end, where its traffic secret will be, and
/// its certificate.
fn server_end(addr: SocketAddr) -> (server::Side, Arc<ServerSecret>, CertificateDer<'static>) {
    // AES-128-GCM only on the server: the sender's key objects are 128-bit. And a first
    // congestion window that holds a whole object, because only one call reserves it.
    let cert = rcgen::generate_simple_self_signed(vec!["localhost".into()]).unwrap();
    let key = PrivateKeyDer::Pkcs8(PrivatePkcs8KeyDer::from(cert.key_pair.serialize_der()));
    let mut provider = rustls::crypto::ring::default_provider();
    provider.cipher_suites.retain(|s| s.suite() == rustls::CipherSuite::TLS13_AES_128_GCM_SHA256);
    let secret = Arc::new(ServerSecret::default());
    let mut tls = rustls::ServerConfig::builder_with_provider(Arc::new(provider))
        .with_protocol_versions(&[&rustls::version::TLS13])
        .unwrap()
        .with_no_client_auth()
        .with_single_cert(vec![cert.cert.der().clone()], key)
        .unwrap();
    tls.key_log = secret.clone();
    let crypto = server::crypto::rustls::QuicServerConfig::try_from(tls).unwrap();
    let mut server_config = server::ServerConfig::with_crypto(Arc::new(crypto));
    let mut cubic = server::congestion::CubicConfig::default();
    // Room for two objects, and never less than Quinn's own first window
    cubic.initial_window((2 * (packets() * (FRAME_DATA + OVERHEAD)) as u64).max(14_720));
    let mut transport = server::TransportConfig::default();
    transport.congestion_controller_factory(Arc::new(cubic));
    // A burst's first packets were seen to reach a client elsewhere behind all its others;
    // three later ones acknowledged are then no sign of loss, only time is.
    // shortcut: for every packet of the connection, so the stack's own losses also wait for
    // the timer; keep the threshold per packet when its own traffic is more than repairs.
    transport.packet_threshold(2 * MOST as u32);
    server_config.transport_config(Arc::new(transport));
    let server = server::Side {
        ep: server::Endpoint::new(Default::default(), Some(Arc::new(server_config)), true, None),
        conn: None,
        addr,
        busy: Default::default(),
        stir: true,
    };
    (server, secret, cert.cert.der().clone())
}

/// A client of its own, yet to connect, and what it connects with. It trusts the certificate
/// given, or with none, any.
fn client_end(
    addr: SocketAddr,
    cert: Option<CertificateDer<'static>>,
) -> (client::Side, client::ClientConfig, Arc<ServerSecret>) {
    let provider = Arc::new(rustls::crypto::ring::default_provider());
    let tls = rustls::ClientConfig::builder_with_provider(provider.clone())
        .with_protocol_versions(&[&rustls::version::TLS13])
        .unwrap();
    let mut tls = match cert {
        Some(cert) => {
            let mut roots = rustls::RootCertStore::empty();
            roots.add(cert).unwrap();
            tls.with_root_certificates(roots).with_no_client_auth()
        }
        None => tls.dangerous().with_custom_certificate_verifier(Arc::new(AnyServer(provider))).with_no_client_auth(),
    };
    let secret = Arc::new(ServerSecret::default());
    tls.key_log = secret.clone();
    let crypto = client::crypto::rustls::QuicClientConfig::try_from(tls).unwrap();
    let mut endpoint_config = client::EndpointConfig::default();
    endpoint_config.cid_generator(|| Box::new(client::RandomConnectionIdGenerator::new(CID_LEN)));
    let client = client::Side {
        ep: client::Endpoint::new(Arc::new(endpoint_config), None, true, None),
        conn: None,
        addr,
        busy: Default::default(),
        stir: true,
    };
    (client, client::ClientConfig::new(Arc::new(crypto)), secret)
}

/// A client and a server of their own, through the handshake, in memory.
fn connect(client_addr: SocketAddr, server_addr: SocketAddr) -> Conn {
    let (mut server, secret, cert) = server_end(server_addr);
    let (mut client, config, _) = client_end(client_addr, Some(cert));
    client.conn = Some(client.ep.connect(Instant::now(), config, server_addr, "localhost").unwrap());
    let last = exchange(&mut client, &mut server).expect("the server sent a 1-RTT packet");
    assert!(client.events().iter().any(|e| matches!(e, client::Event::Connected)), "handshake");
    Conn::new(Some(client), server, &secret, &last)
}

/// A UDP socket, and what a thread has taken from it.
type Wire = (UdpSocket, mpsc::Receiver<(Vec<u8>, SocketAddr)>);

/// Asks for a receive buffer that holds a burst: past the kernel's limit with CAP_NET_ADMIN,
/// which this says it had, up to the limit without.
fn receive_buffer(socket: &UdpSocket) -> bool {
    extern "C" {
        fn setsockopt(fd: i32, level: i32, name: i32, value: *const i32, len: u32) -> i32;
    }
    let (bytes, sol_socket, so_rcvbuf, so_rcvbufforce) = (1i32 << 25, 1, 8, 33);
    let forced = unsafe { setsockopt(socket.as_raw_fd(), sol_socket, so_rcvbufforce, &bytes, 4) } == 0;
    if !forced {
        unsafe { setsockopt(socket.as_raw_fd(), sol_socket, so_rcvbuf, &bytes, 4) };
    }
    forced
}

/// The socket at `local`. The sender's packets come faster than they are taken here, so a
/// thread empties the socket, and the socket gets room for a whole burst: the card's limit
/// for an unprivileged one is about 90 of these packets, and a stall of a millisecond then
/// loses some (the kernel counted them).
fn wire(local: SocketAddr) -> Wire {
    let socket = UdpSocket::bind(local).expect("bind LOCAL_IP:4443");
    if !receive_buffer(&socket) {
        println!("no CAP_NET_ADMIN to enlarge the receive buffer: datagrams may be lost at this socket");
    }
    let (tx, rx) = mpsc::channel();
    let taker = socket.try_clone().unwrap();
    thread::spawn(move || {
        let mut buf = [0; 2048];
        while let Ok((len, from)) = taker.recv_from(&mut buf) {
            let _ = tx.send((buf[..len].to_vec(), from));
        }
    });
    (socket, rx)
}

/// `remote`: n servers behind one socket, each through the handshake with the next client
/// that turns up there, which is known by its address from then on.
fn accept(n: usize, addr: SocketAddr, (socket, rx): &Wire) -> Vec<Conn> {
    let mut ends: Vec<_> = (0..n).map(|_| server_end(addr)).collect();
    let (mut peers, mut last, mut connected) = (Vec::new(), vec![None; n], vec![false; n]);
    let deadline = Instant::now() + Duration::from_secs(60);
    while !(connected.iter().all(|c| *c) && last.iter().all(Option::is_some)) {
        let so_far = connected.iter().filter(|c| **c).count();
        assert!(Instant::now() < deadline, "{so_far} of {n} clients connected within a minute");
        if let Ok((datagram, from)) = rx.recv_timeout(Duration::from_millis(2)) {
            let i = peers.iter().position(|p| *p == from).unwrap_or_else(|| (peers.push(from), peers.len() - 1).1);
            if i < n {
                ends[i].0.receive(from, &datagram);
            }
        }
        for i in 0..peers.len().min(n) {
            let server = &mut ends[i].0;
            if server.conn.is_none() {
                continue;
            }
            server.timeout();
            connected[i] |= server.events().iter().any(|e| matches!(e, server::Event::Connected));
            while let Some(d) = server.transmit() {
                let _ = socket.send_to(&d, peers[i]);
                if d[0] & 0x80 == 0 {
                    last[i] = Some(d);
                }
            }
        }
    }
    let ends = ends.into_iter().zip(peers).zip(last);
    ends.map(|(((server, secret, _), peer), last)| Conn { far: Some(peer), ..Conn::new(None, server, &secret, &last.unwrap()) })
        .collect()
}

/// `remote`: what the clients sent goes to their servers, and what the servers have to send,
/// out.
fn pump(conns: &mut [Conn], (socket, rx): &Wire) {
    while let Ok((datagram, from)) = rx.try_recv() {
        if let Some(c) = conns.iter_mut().find(|c| c.far == Some(from)) {
            c.server.receive(from, &datagram);
        }
    }
    for c in conns {
        while let Some(d) = c.server.transmit() {
            let _ = socket.send_to(&d, c.far.expect("a remote client"));
        }
    }
}

/// The smoothed round trip each server has measured so far.
fn round_trips(conns: &mut [Conn]) -> String {
    let mut all: Vec<Duration> = conns.iter_mut().map(|c| c.server.conn().stats().path.rtt).collect();
    all.sort();
    format!("round trips as the servers have them: median {:.2?}, longest {:.2?}", all[all.len() / 2], all[all.len() - 1])
}

/// Numbers in the order given, each run of consecutive ones as first-last.
fn runs(numbers: &[u32]) -> String {
    let mut out = String::new();
    for (i, n) in numbers.iter().enumerate() {
        let (starts, ends) = (i == 0 || numbers[i - 1] + 1 != *n, numbers.get(i + 1) != Some(&(n + 1)));
        match (starts, ends) {
            (true, true) => out += &format!(" {n}"),
            (true, false) => out += &format!(" {n}-"),
            (false, true) => out += &n.to_string(),
            (false, false) => {}
        }
    }
    out.trim_start().into()
}

/// What every stream of an object carries. mmo_bench.c lays out the same.
fn object() -> Vec<u8> {
    (0..bytes()).map(|i| (i % 251) as u8).collect()
}

/// `client`: n clients with a socket each at `local`, for the servers of a `remote` process.
fn clients(local: IpAddr, server_addr: SocketAddr, n: usize, drop: Option<usize>) -> ! {
    struct Far {
        side: client::Side,
        socket: UdpSocket,
        streams: Vec<(client::StreamId, Vec<u8>)>, // being read
        objects: usize,                            // read whole and as sent
        wrong: usize,
        datagrams: usize,
        overtaken: usize, // other datagrams of the server's that came between an object's
        secret: Arc<ServerSecret>,
        number: u32,      // the last object datagram's packet number
        disordered: usize, // object datagrams with a lower number than the one before
        numbers: Vec<u32>, // every object datagram's, as they came
        closed: Option<(bool, String)>, // by the server, and how
    }
    let data = object();
    let connect = |_| {
        let socket = UdpSocket::bind((local, 0)).expect("bind LOCAL_IP");
        socket.set_nonblocking(true).unwrap();
        receive_buffer(&socket); // an object's packets come to a socket within a millisecond
        let (mut side, config, secret) = client_end(socket.local_addr().unwrap(), None);
        side.conn = Some(side.ep.connect(Instant::now(), config, server_addr, "localhost").unwrap());
        let (streams, closed) = (Vec::new(), None);
        Far { side, socket, streams, objects: 0, wrong: 0, datagrams: 0, overtaken: 0, secret, number: 0, disordered: 0, numbers: Vec::new(), closed }
    };
    let mut fars: Vec<Far> = (0..n).map(connect).collect();
    let (mut arrived, mut withheld, mut updated, mut buf) = (0, None, false, [0; 2048]);
    let deadline = Instant::now() + Duration::from_secs(120);
    while fars.iter().any(|f| f.closed.is_none()) && Instant::now() < deadline {
        for (i, f) in fars.iter_mut().enumerate().filter(|(_, f)| f.closed.is_none()) {
            while let Ok((len, from)) = f.socket.recv_from(&mut buf) {
                // drop=N counts the datagrams with a short header that are as long as an object's:
                // a full frame's, or its last one's, which a short one of the stack's own can match
                if (len == FRAME_DATA + OVERHEAD || len == last() + OVERHEAD) && buf[0] & 0x80 == 0 {
                    (arrived, f.datagrams) = (arrived + 1, f.datagrams + 1);
                    // In what order did they come?
                    let secret = f.secret.0.lock().unwrap().clone().expect("the server's traffic secret");
                    let number = packet_number(&expand(&secret, "quic hp"), &buf[..len]);
                    f.disordered += (number < f.number) as usize;
                    f.number = number;
                    f.numbers.push(number);
                    if drop == Some(arrived) {
                        withheld = Some(i);
                        continue;
                    }
                } else if f.datagrams % packets() != 0 {
                    f.overtaken += 1; // the stack sent it after it reserved the object's packets
                }
                f.side.receive(from, &buf[..len]);
            }
            f.side.timeout();
            // The application: every stream to its end, as its bytes come
            while let Some(id) = f.side.conn().streams().accept(client::Dir::Uni) {
                f.streams.push((id, Vec::new()));
            }
            let conn = f.side.conn();
            f.streams.retain_mut(|(id, bytes)| {
                let mut recv = conn.recv_stream(*id);
                let Ok(mut chunks) = recv.read(true) else { return false };
                let finished = loop {
                    match chunks.next(usize::MAX) {
                        Ok(Some(chunk)) => bytes.extend_from_slice(&chunk.bytes),
                        Ok(None) => break true,
                        Err(_) => break false,
                    }
                };
                let _ = chunks.finalize();
                if finished && bytes[..] != b"earlier"[..] {
                    *if *bytes == data { &mut f.objects } else { &mut f.wrong } += 1;
                }
                !finished
            });
            if i == n - 1 && f.objects == 1 && !updated {
                f.side.conn().force_key_update(); // its server follows when it hears of it
                updated = true;
            }
            for event in f.side.events() {
                if let client::Event::ConnectionLost { reason } = event {
                    f.closed = Some((matches!(reason, client::ConnectionError::ApplicationClosed(_)), reason.to_string()));
                }
            }
            while let Some(d) = f.side.transmit() {
                let _ = f.socket.send_to(&d, server_addr);
            }
        }
        sleep(Duration::from_micros(100));
    }

    let (mut passed, mut overtaken, mut disordered) = (0, 0, 0);
    for (i, f) in fars.iter_mut().enumerate() {
        let (by_server, how) = f.closed.clone().unwrap_or((false, "still open".into()));
        let fine = f.objects == OBJECTS && f.wrong == 0 && f.streams.is_empty() && by_server;
        passed += fine as usize;
        (overtaken, disordered) = (overtaken + f.overtaken, disordered + f.disordered);
        if n <= 8 || !fine || withheld == Some(i) || f.disordered > 0 {
            let stats = f.side.conn().stats();
            let (rtt, frames) = (stats.path.rtt, stats.frame_rx.stream);
            println!(
                "  client {i} at {}: {} objects whole and as sent, {} not, {} streams unfinished; {} of the objects' \
                 datagrams{}, {} out of order{}, {} others in between; {frames} STREAM frames opened; {how}; round trip {rtt:.2?}",
                f.side.addr,
                f.objects,
                f.wrong,
                f.streams.len(),
                f.datagrams,
                if withheld == Some(i) { ", one withheld" } else { "" },
                f.disordered,
                if f.disordered == 0 { String::new() } else { format!(" (packet numbers {})", runs(&f.numbers)) },
                f.overtaken,
            );
        }
    }
    println!(
        "{passed} of {n} clients read {OBJECTS} objects whole and as sent before their servers closed; {disordered} of the \
         objects' datagrams came after one with a later packet number, and {overtaken} other datagrams of a server \
         between the datagrams of an object"
    );
    exit((passed != n) as i32)
}

/// The next stream the client's application has not seen: its name, bytes, and whether they
/// run to the stream's end.
fn read(client: &mut client::Side) -> Option<(String, Vec<u8>, bool)> {
    let id = client.conn().streams().accept(client::Dir::Uni)?;
    let (mut bytes, mut finished) = (Vec::new(), false);
    let mut recv = client.conn().recv_stream(id);
    let mut chunks = recv.read(true).unwrap();
    loop {
        match chunks.next(usize::MAX) {
            Ok(Some(chunk)) => bytes.extend_from_slice(&chunk.bytes),
            Ok(None) => break finished = true,
            Err(_) => break,
        }
    }
    let _ = chunks.finalize();
    Some((id.to_string(), bytes, finished))
}

/// What a building thread did with its connections' copies of an object: time writing the
/// streams, building the packets, posting their seals, collecting the seals and applying
/// header protection, polling an engine that had nothing done, and giving it a connection's
/// new key (the last four with `engine` only); its time in all; and the datagrams of each copy
struct Work {
    times: [Duration; 6],
    wall: Duration,
    copies: Vec<Vec<Vec<u8>>>,
}

/// Bytes that hold a share's copies of an object: its packets carry at least 1,000 bytes each,
/// in datagrams of at most 1,500
fn room(share: usize) -> usize {
    share * (bytes() / 1000 + 2) * 1500
}

/// arm: writes the object on each connection's stream and builds and seals its copy with
/// offload_build, all of them in `buf`, as `engine` does in its own
fn build(buf: &mut Vec<u8>, conns: &mut [Conn], ids: &[server::StreamId], data: &[u8]) -> Work {
    let begin = Instant::now();
    let (mut times, mut copies) = ([Duration::ZERO; 6], Vec::new());
    buf.clear();
    for (c, &id) in conns.iter_mut().zip(ids) {
        let conn = c.server.conn();
        let start = Instant::now();
        assert_eq!(conn.send_stream(id).write(data).unwrap(), data.len());
        conn.send_stream(id).finish().unwrap();
        times[0] += start.elapsed();
        let start = Instant::now();
        copies.push(conn.offload_build(start, id, buf));
        times[1] += start.elapsed();
    }
    let wall = begin.elapsed();
    let copies = copies.into_iter().map(|copy| copy.into_iter().map(|d| buf[d].to_vec()).collect()).collect();
    Work { times, wall, copies }
}

#[cfg(quic_open_doca)]
mod engine;
#[cfg(not(quic_open_doca))]
mod engine {
    //! Built without DOCA: main refuses engine mode before it gets here.
    use super::*;

    pub struct Engine;

    pub fn start(_: &[Conn], _: usize, _: usize, _: usize, _: bool) -> Vec<Engine> {
        unreachable!()
    }

    pub fn work(_: &mut Engine, _: &mut [Conn], _: &[server::StreamId], _: &[u8]) -> Work {
        unreachable!()
    }
}

fn main() {
    let mut args: Vec<String> = env::args().skip(1).collect();
    let mut option = |name: &str| {
        let at = args.iter().take(6).position(|a| a.starts_with(name))?;
        Some(args.remove(at)[name.len()..].to_string())
    };
    let number = |text: Option<String>| text.map(|text| text.parse::<usize>().expect("a number"));
    let (n, drop) = (number(option("conns=")).unwrap_or(4), number(option("drop=")));
    let far: Option<SocketAddr> = option("far=").map(|text| text.parse().expect("far=IP:PORT"));
    let reorder = option("reorder").is_some();
    let (threads, warm) = (number(option("threads=")), number(option("warm=")).unwrap_or(0));
    let (depth, group) = (number(option("depth=")), number(option("group=")));
    let via = option("via=");
    if let Some(bytes) = number(option("bytes=")) {
        assert!((1..=MOST * FRAME_DATA).contains(&bytes), "bytes= is 1 to {}", MOST * FRAME_DATA);
        BYTES.store(bytes, Ordering::Relaxed);
    }
    let remote = args.get(1).is_some_and(|a| a == "remote") && (args.remove(1), true).1;
    if args.len() < 2 || n == 0 {
        eprintln!(
            "usage: quic-open LOCAL_IP [conns=N] [drop=N] [bytes=N] [warm=N] [reorder] [far=IP:PORT] [remote] (soft | stack | arm [threads=N] | engine [threads=N] [depth=N] [group=N] [via=dpdk] | SENDER [ARG...])\n\
             \x20      quic-open LOCAL_IP [conns=N] [drop=N] [bytes=N] client SERVER_IP"
        );
        exit(2);
    }
    let local_ip: IpAddr = args[0].parse().expect("LOCAL_IP");
    if args[1] == "client" {
        let server_ip: IpAddr = args.get(2).and_then(|ip| ip.parse().ok()).expect("SERVER_IP");
        clients(local_ip, SocketAddr::new(server_ip, 4443), n, drop);
    }
    let (soft, stack, engine) = (args[1] == "soft", args[1] == "stack", args[1] == "engine");
    // arm and engine: threads that build the copies, each for its share of the connections
    let arm = args[1] == "arm" || engine;
    let threads = threads.unwrap_or(1);
    assert!(threads >= 1 && (arm || threads == 1), "threads=N, 1 or more, goes with arm or engine");
    assert!(engine || (depth.is_none() && group.is_none() && via.is_none()), "depth=, group= and via= go with engine");
    assert!(via.as_ref().map_or(true, |via| via == "doca" || via == "dpdk"), "via= is doca or dpdk");
    let dpdk = via.is_some_and(|via| via == "dpdk");
    let (depth, group) = (depth.unwrap_or(64), group.unwrap_or(1));
    let most = if dpdk { 4096 } else { 256 }; // see engine.c
    assert!((1..=most).contains(&depth) && (1..=depth).contains(&group), "depth=N is 1 to {most}, and group=N 1 to that");
    assert!(!engine || cfg!(quic_open_doca), "engine needs DOCA's headers where it was built: build it on the card");
    assert!(warm == 0 || stack || arm, "warm=N goes with stack, arm or engine");
    let local = SocketAddr::new(local_ip, 4443);
    // What the clients know their servers by. In this process it only has to differ from
    // their own address, which is where the sender's frames arrive.
    let server_addr: SocketAddr = if remote { local } else { "10.200.0.51:4443".parse().unwrap() };
    assert!(!(remote && (stack || arm || far.is_some())), "remote goes with soft or a SENDER, and without far=");
    assert!(far.is_none() || !(soft || stack || arm), "far= is for a SENDER");
    assert!(!reorder || (!remote && !stack && !arm && drop.is_none()), "reorder is for clients here, an outside sender, and no drop=");
    assert!(!reorder || packets() > 20, "reorder needs an object of more than 20 packets");
    let wire = (remote || !(soft || stack || arm)).then(|| wire(local));
    let remote_wire = wire.as_ref().filter(|_| remote);

    let mut conns: Vec<Conn> = match remote_wire {
        Some(wire) => accept(n, server_addr, wire),
        None => (0..n).map(|_| connect(local, server_addr)).collect(),
    };
    match remote {
        true => println!("{n} handshakes done with clients elsewhere, the first at {}", conns[0].far.unwrap()),
        false => println!("{n} handshakes done in memory: {local} knows each server as {server_addr}"),
    }
    for (i, c) in conns.iter_mut().enumerate().filter(|(i, _)| i % 2 == 1 && !remote) {
        c.far = far.map(|far| SocketAddr::new(far.ip(), far.port() + i as u16));
    }
    // The first connection has had a stream, so an object is a different stream there.
    let c = &mut conns[0];
    let earlier = c.server.conn().streams().open(server::Dir::Uni).expect("a stream");
    c.server.conn().send_stream(earlier).write(b"earlier").unwrap();
    c.server.conn().send_stream(earlier).finish().unwrap();
    if let Some(client) = &mut c.client {
        exchange(client, &mut c.server);
        assert_eq!(read(client).map(|(_, bytes, _)| bytes), Some(b"earlier".to_vec()));
    }
    // remote: that stream and the handshakes' last words go out before the sender is started,
    // because a packet a server sends itself while the sender still holds earlier numbers
    // of that connection overtakes them, and its acknowledgement makes them look lost.
    let settle = |conns: &mut Vec<Conn>| {
        for _ in 0..if remote { 100 } else { 0 } {
            pump(conns, remote_wire.unwrap());
            sleep(Duration::from_millis(1));
            conns.iter_mut().for_each(|c| c.server.timeout());
        }
    };
    settle(&mut conns);

    // SENDER takes seconds to set up and says when it can send; then it stays up.
    let mut sender = (!soft && !stack && !arm).then(|| {
        let mut child = Command::new(&args[1])
            .args(&args[2..])
            .arg(server_addr.to_string())
            .args(conns.iter().flat_map(|c| [hex(&c.hp), hex(&c.cid), c.far.unwrap_or(local).to_string()]))
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .spawn()
            .expect("start SENDER");
        // Its lines come through a channel: the servers go on while it sends
        let (tx, output) = mpsc::channel();
        let lines = BufReader::new(child.stdout.take().unwrap()).lines().map_while(Result::ok);
        std::thread::spawn(move || lines.for_each(|line| tx.send(line).unwrap_or(())));
        let ready = output.iter().inspect(|line| if line != "ready" { println!("{line}") }).any(|line| line == "ready");
        assert!(ready, "SENDER set up");
        (child.stdin.take().unwrap(), output, child)
    });
    settle(&mut conns); // what the clients sent meanwhile
    println!("before the objects: {}", round_trips(&mut conns));

    let data = object();
    let (mut arrived, mut ok, mut losses) = (0, true, 0);
    // Arm time the servers' stacks take for the objects: writing, reserving (or with arm,
    // building and sealing), and from here on sending and receiving.
    let (mut writing, mut reserving) = (Duration::ZERO, Duration::ZERO);
    // arm: packets built, and the slowest thread's time for each object, summed
    let (mut built, mut building) = (0, Duration::ZERO);
    // arm: what the threads spent, summed over them (see Work), and their time in all
    let (mut spent, mut walls) = ([Duration::ZERO; 6], Duration::ZERO);
    // engine: a context per thread, kept for the run, its keys made before the first object
    let share = n.div_ceil(threads);
    let mut engines = if engine { engine::start(&conns, share, depth, group, dpdk) } else { Vec::new() };
    // arm: a buffer per thread, its pages touched before the first object as an engine's are
    let mut bufs = vec![vec![1; if engine { 0 } else { room(share) }]; if arm { threads } else { 0 }];
    for object in 0..warm + OBJECTS {
        if object == warm {
            // Only what follows is reported
            (writing, reserving, built, building) = (Duration::ZERO, Duration::ZERO, 0, Duration::ZERO);
            (spent, walls) = Default::default();
            conns.iter_mut().for_each(|c| c.server.busy = Default::default());
        }
        if let (1, Some(client)) = (object, &mut conns[n - 1].client) {
            client.conn().force_key_update(); // the server follows when it hears of it
        }
        // Every server's application writes the object on a stream; unless the stack is to
        // send it itself, its first transmission goes to the sender. A stack takes the moment
        // of the call as the packets' send time, and measures the round trip from it.
        let (mut streams, mut lines, mut sealed) = (Vec::new(), String::new(), Vec::new());
        for (i, c) in conns.iter_mut().enumerate() {
            let start = Instant::now();
            let stream = c.server.conn().streams().open(server::Dir::Uni).expect("a stream");
            // arm: the thread that builds the copy writes it, as a relay's worker would
            if !arm {
                assert_eq!(c.server.conn().send_stream(stream).write(&data).unwrap(), data.len());
                c.server.conn().send_stream(stream).finish().unwrap();
            }
            writing += start.elapsed();
            let id = server::VarInt::from(stream).into_inner();
            let before = c.server.conn().stats();
            if stack || arm {
                streams.push((stream, id, before, String::new()));
                continue;
            }
            let start = Instant::now();
            let packets = c.server.conn().offload_stream(start, stream, FRAME_DATA, OVERHEAD);
            reserving += start.elapsed();
            assert_eq!(packets.len(), self::packets(), "the congestion window holds the object");
            for (j, p) in packets.iter().enumerate() {
                let start = j * FRAME_DATA; // the frames the sender lays out
                let frame = start as u64..(start + FRAME_DATA).min(bytes()) as u64;
                assert_eq!((p.offsets.clone(), p.fin), (frame, j == packets.len() - 1));
            }
            // RFC 9001 6: a key update flips the phase bit and moves key and IV one step on.
            // Two updates between objects would look like none, but the second cannot start
            // before the peer has acknowledged a packet of the first.
            assert!(packets.iter().all(|p| p.key_phase == packets[0].key_phase));
            let updated = packets[0].key_phase != c.phase;
            if updated {
                c.secret = expand::<32>(&c.secret, "quic ku").to_vec();
                (c.key, c.iv, c.phase) = (expand(&c.secret, "quic key"), expand(&c.secret, "quic iv"), !c.phase);
            }
            if sender.is_some() {
                let numbers: Vec<String> = packets.iter().map(|p| p.number.to_string()).collect();
                lines += &format!("{i} {id} {} {} {} {} {}\n", c.phase as u8, hex(&c.key), hex(&c.iv), bytes(), numbers.join(","));
            } else {
                sealed.extend(packets.iter().map(|p| seal(&c.key, &c.iv, &c.hp, &c.cid, id, p)));
            }
            let packets = format!(
                ", packets {} to {}, key phase {}{}",
                packets[0].number,
                packets[packets.len() - 1].number,
                c.phase as u8,
                if updated { " with new keys" } else { "" }
            );
            streams.push((stream, id, before, packets));
        }
        // The packets each connection's client is to get of the object
        let mut want = vec![packets(); n];
        if arm {
            let ids: Vec<_> = streams.iter().map(|s| s.0).collect();
            let data = &data;
            let works: Vec<Work> = thread::scope(|scope| {
                let (mut engines, mut bufs) = (engines.iter_mut(), bufs.iter_mut());
                let workers: Vec<_> = conns
                    .chunks_mut(share)
                    .zip(ids.chunks(share))
                    .map(|(conns, ids)| {
                        let (engine, buf) = (engines.next(), bufs.next().expect("a buffer per thread"));
                        scope.spawn(move || match engine {
                            Some(engine) => engine::work(engine, conns, ids, data),
                            None => build(buf, conns, ids, data),
                        })
                    })
                    .collect();
                workers.into_iter().map(|w| w.join().expect("a building thread")).collect()
            });
            // The slowest thread's: after it a thread copies the datagrams out for the clients
            building += works.iter().map(|w| w.wall).max().unwrap();
            for (i, copy) in works.iter().flat_map(|w| &w.copies).enumerate() {
                want[i] = copy.len();
                streams[i].3 = format!(", {} packets built", copy.len());
                sealed.extend(copy.iter().cloned());
            }
            for w in &works {
                spent.iter_mut().zip(w.times).for_each(|(sum, time)| *sum += time);
                walls += w.wall;
            }
            writing += works.iter().map(|w| w.times[0]).sum::<Duration>();
            reserving += works.iter().map(|w| w.times[1] + w.times[2] + w.times[3]).sum::<Duration>();
            built += want.iter().sum::<usize>();
        }
        println!(
            "object {object}: each of {n} servers {}",
            match (stack, arm) {
                (true, _) => "is to send it itself".into(),
                (_, true) if engine => format!("built it itself and sealed it on the engine, on {threads} threads, {depth} seals in flight on each, {group} posted at a time through {}", if dpdk { "DPDK" } else { "DOCA" }),
                (_, true) => format!("built and sealed it itself, on {threads} threads"),
                _ => format!("recorded {} packets as sent without building them", packets()),
            }
        );

        // A datagram goes to the client whose connection ID it bears; a client that has all
        // of the object answers at once.
        let (mut got, mut withheld, mut astray, mut disordered, mut before) = (vec![0; n], None, 0, 0, vec![0; n]);
        let mut late = vec![Vec::new(); n];
        let mut deliver = |conns: &mut Vec<Conn>, datagram: &[u8], from: SocketAddr| {
            let Some(i) = conns.iter().position(|c| datagram.get(1..1 + CID_LEN) == Some(&c.cid[..])) else { return };
            (arrived, got[i]) = (arrived + 1, got[i] + 1);
            let c = &mut conns[i];
            // Only the outside sender's packet numbers are 4 bytes at a fixed place
            if !arm {
                let number = packet_number(&c.hp, datagram);
                disordered += (number < before[i]) as usize;
                before[i] = number;
            }
            if drop == Some(arrived) {
                return withheld = Some(i);
            }
            let client = c.client.as_mut().expect("the clients are here");
            astray += (from != c.far.unwrap_or(server_addr)) as usize; // it went to another's address
            // reorder: as a first burst was seen to reach a client elsewhere, its first 8
            // datagrams after the 20th, and the client's acknowledgement in between
            if reorder && object == 0 && got[i] <= 8 {
                return late[i].push(datagram.to_vec());
            }
            client.receive(server_addr, datagram);
            if reorder && object == 0 && got[i] == 20 {
                exchange(client, &mut c.server);
                late[i].drain(..).for_each(|d| client.receive(server_addr, &d));
            }
            if got[i] == want[i] {
                exchange(client, &mut c.server);
            }
        };
        // A sender that has died leaves the object to the servers' own retransmission
        let told = sender.as_mut().is_some_and(|(stdin, ..)| stdin.write_all((lines + "flush\n").as_bytes()).is_ok());
        match (&wire, remote) {
            // Sealed here: straight to each client's address, as the sender's frames go
            (Some((socket, _)), true) => sealed.iter().for_each(|d| {
                let to = conns.iter().find(|c| d[1..1 + CID_LEN] == c.cid[..]).and_then(|c| c.far);
                let _ = socket.send_to(d, to.expect("a remote client"));
            }),
            (Some((_, rx)), false) => {
                for _ in 0..if told { n * packets() } else { 0 } {
                    let Ok((datagram, from)) = rx.recv_timeout(Duration::from_millis(500)) else { break };
                    deliver(&mut conns, &datagram, from);
                }
            }
            (None, _) => sealed.iter().for_each(|d| deliver(&mut conns, d, server_addr)),
        }

        // The sender says "out N" when connection N's packets have left; until its server
        // hears that (`offload_sent`) the stack sends nothing of its own on that connection.
        // Such a packet has a later number than the ones the sender still holds, gets to the
        // client before them, and its acknowledgement makes the server call them lost (seen
        // with clients elsewhere: 20 to 40 of an object's 64, none of them missing). The
        // clients count such datagrams, and the ones of an object that come out of order.
        // The sender's last line of an object is its summary.
        let mut out = None;
        if !told && !arm {
            // Sealed here, or the sender has died: nothing holds the packets any more
            let start = Instant::now();
            conns.iter_mut().for_each(|c| c.server.conn().offload_sent(start));
            reserving += start.elapsed();
        }
        let mut hear = |conns: &mut Vec<Conn>, out: &mut Option<String>, line: String| match line.strip_prefix("out ") {
            Some(i) => {
                let start = Instant::now();
                conns[i.parse::<usize>().expect("out N")].server.conn().offload_sent(start);
                reserving += start.elapsed();
            }
            None => *out = Some(line),
        };

        // Acknowledgements to the servers, and whatever they send to the clients, until every
        // server has seen its stream acknowledged or given up.
        let (mut acked, mut lost) = (vec![false; n], vec![None; n]);
        let deadline = Instant::now() + Duration::from_secs(3);
        while (0..n).any(|i| !acked[i] && lost[i].is_none()) && Instant::now() < deadline {
            if let Some((_, output, _)) = sender.as_ref().filter(|_| told) {
                output.try_iter().for_each(|line| hear(&mut conns, &mut out, line));
            }
            if let Some(wire) = remote_wire {
                pump(&mut conns, wire);
            }
            for (i, c) in conns.iter_mut().enumerate() {
                if let Some(client) = &mut c.client {
                    exchange(client, &mut c.server);
                }
                for event in c.server.events() {
                    match event {
                        server::Event::Stream(server::StreamEvent::Finished { id }) if id == streams[i].0 => acked[i] = true,
                        server::Event::ConnectionLost { reason } => lost[i] = Some(reason.to_string()),
                        _ => {}
                    }
                }
            }
            // Delayed acknowledgements and loss timers; a client elsewhere measures the wait
            sleep(Duration::from_micros(if remote { 200 } else { 2000 }));
            for c in &mut conns {
                c.client.iter_mut().for_each(|client| client.timeout());
                c.server.timeout();
            }
        }
        // A stream can be acknowledged before the sender has said its last packet is out
        if let Some((_, output, _)) = sender.as_ref().filter(|_| told) {
            while out.is_none() {
                let Ok(line) = output.recv_timeout(Duration::from_secs(6)) else { break };
                hear(&mut conns, &mut out, line);
            }
        }
        out.into_iter().for_each(|line| println!("  {line}"));
        if disordered > 0 {
            println!("  {disordered} datagrams came after one of their connection with a later packet number");
        }
        if astray > 0 {
            println!("  {astray} datagrams came from another address than their connection's");
            ok = false;
        }
        for (i, c) in conns.iter_mut().enumerate() {
            let (_, id, before, packets) = &streams[i];
            let read = c.client.as_mut().map(|client| read(client).unwrap_or(("no stream".into(), Vec::new(), false)));
            let stats = c.server.conn().stats();
            let lost_packets = stats.path.lost_packets - before.path.lost_packets;
            let frames = stats.frame_tx.stream - before.frame_tx.stream - if stack { 0 } else { want[i] as u64 };
            let state = lost[i].clone().unwrap_or_else(|| if acked[i] { "all acknowledged" } else { "still waiting" }.into());
            // One line a connection says little at a hundred connections: then only the odd ones
            // Whether the application got it is for a client elsewhere to say
            let whole = |(_, bytes, finished): &(String, Vec<u8>, bool)| *finished && *bytes == data && (stack || got[i] == want[i]);
            let fine = acked[i] && read.as_ref().map_or(true, whole);
            ok &= fine && (stack || remote || (withheld == Some(i)) == (lost_packets > 0));
            losses += (lost_packets > 0) as usize;
            if n <= 8 || !fine || lost_packets > 0 {
                let client = match &read {
                    None => format!("to {}", c.far.expect("a remote client")),
                    Some((name, bytes, finished)) => format!(
                        "{} datagrams{}{}; the application read {} bytes of {name}, {}, {}",
                        got[i],
                        c.far.map_or(String::new(), |far| format!(" by way of {far}")),
                        if withheld == Some(i) { ", one withheld" } else { "" },
                        bytes.len(),
                        if *finished { "to the end" } else { "NOT to the end" },
                        if *bytes == data { "all as sent" } else { "NOT as sent" },
                    ),
                };
                println!(
                    "  connection {i}: stream {id}{packets}; {client}; the server: {state}, {lost_packets} lost, {frames} \
                     STREAM frames of its own, round trip {:.2?}",
                    stats.path.rtt,
                );
            }
        }
        println!("  {}", round_trips(&mut conns));
    }
    if let Some(wire) = remote_wire {
        println!("{losses} times a server found packets of an object lost; {} expected", drop.is_some() as usize);
        ok &= losses == drop.is_some() as usize;
        // The clients stop when their servers say so, and may ask again if they miss it
        conns.iter_mut().for_each(|c| c.server.conn().close(Instant::now(), 0u32.into(), bytes::Bytes::new()));
        for _ in 0..50 {
            pump(&mut conns, wire);
            sleep(Duration::from_millis(1));
        }
    }
    let copies = (n * OBJECTS) as u32;
    let [sending, receiving] = conns.iter().fold([Duration::ZERO; 2], |sum, c| [sum[0] + c.server.busy[0], sum[1] + c.server.busy[1]]);
    let all = writing + reserving + sending + receiving;
    // arm: the packets offload_build made of a copy, which its MTU and header sizes decide
    let per_copy = if arm { built.div_ceil(copies as usize) } else { packets() };
    println!(
        "Arm time in the servers' stacks for a copy of {per_copy} packets, {} bytes, mean of {copies}: writing the stream {:.1?}, \
         {} {:.1?}, sending {:.1?}, acknowledgements and timers {:.1?}; {:.1?} in all, {:.2?} a packet",
        bytes(),
        writing / copies,
        if arm { "building and sealing its packets" } else { "reserving its packets" },
        reserving / copies,
        sending / copies,
        receiving / copies,
        all / copies,
        all / copies / per_copy as u32,
    );
    if arm {
        // Everything a thread did but writing the streams, polling an idle engine, and giving
        // it new keys: every connection here updates its keys once, early on
        println!(
            "a building thread was busy {:.0} ns a packet, stream writes aside; new keys took {:.1?} in all",
            (walls - spent[0] - spent[4] - spent[5]).as_nanos() as f64 / built as f64,
            spent[5],
        );
    }
    if arm && !engine {
        println!(
            "offload_build on {threads} threads: {:.2?} a packet on a thread; writing and building, {:.0} packets/s from all of them together; {:.1?} a copy on a thread",
            reserving / built as u32,
            built as f64 / building.as_secs_f64(),
            walls / copies,
        );
    }
    if engine {
        let packets = built as u32;
        println!(
            "engine through {} on {threads} threads, {depth} seals in flight on each, posted in groups of {group}: Arm time {:.2?} a packet (building {:.2?}, posting the seal {:.2?}, \
             collecting it and header protection {:.2?}), and {:.2?} a packet polling while nothing was done; {:.1?} a copy on a thread; \
             writing, building and sealing, {:.0} packets/s from all of them together",
            if dpdk { "DPDK" } else { "DOCA" },
            (spent[1] + spent[2] + spent[3]) / packets,
            spent[1] / packets,
            spent[2] / packets,
            spent[3] / packets,
            spent[4] / packets,
            walls / copies,
            built as f64 / building.as_secs_f64(),
        );
    }
    let sent = sender.map_or(true, |(stdin, output, mut child)| {
        std::mem::drop(stdin); // the sender stops when its input ends
        output.iter().for_each(|line| println!("{line}"));
        child.wait().unwrap().success()
    });
    exit(!(ok && sent) as i32);
}
