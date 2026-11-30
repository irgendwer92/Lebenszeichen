//! Setting up a satellite over BLE (`wire-format.md`, "Setup over BLE").
//!
//! Pure protocol, no Bluetooth: fragments, the key exchange with commitment
//! and check code, and the sealed inner messages. [`PhoneSession`] is the
//! full device's side; [`SatSession`] is the satellite's, the reference the
//! C library reproduces byte for byte.

use crypto_box::SecretKey;
use crypto_secretbox::XSalsa20Poly1305;
use crypto_secretbox::aead::{Aead, KeyInit};
use curve25519_dalek::montgomery::MontgomeryPoint;
use rand_core::CryptoRngCore;

use crate::crypto::{sha256, six_digits};

pub const SERVICE_UUID: &str = "4f95136e-a776-489b-8e01-42757edbd79c";
pub const RX_UUID: &str = "4f95136e-a776-489b-8e01-42757edbd79d";
pub const TX_UUID: &str = "4f95136e-a776-489b-8e01-42757edbd79e";

/// Largest message, after putting the fragments together.
pub const MAX_MESSAGE: usize = 512;
/// Largest part of a setup in one `setup part`.
pub const SETUP_PART: usize = 200;
/// Most parts of one setup.
pub const MAX_PARTS: usize = 80;
/// Seconds without progress after which either side gives up.
pub const TIMEOUT_SECS: u64 = 120;

const T_COMMIT: u8 = 0x01;
const T_OFFER: u8 = 0x02;
const T_REVEAL: u8 = 0x03;
const T_SEALED: u8 = 0x10;

const I_CONFIRMED: u8 = 0x20;
const I_PRESSED: u8 = 0x21;
const I_SETUP: u8 = 0x22;
const I_WIFI: u8 = 0x23;
const I_STATUS: u8 = 0x30;
const I_ABORT: u8 = 0x31;

const FROM_PHONE: u8 = 0x50;
const FROM_SATELLITE: u8 = 0x53;

/// Steps and failures of `status`.
pub mod step {
    pub const STORED: u8 = 0x01;
    pub const WIFI_CONNECTED: u8 = 0x02;
    pub const RELAY_REACHED: u8 = 0x03;
    pub const SETUP_REFUSED: u8 = 0x81;
    pub const WIFI_FAILED: u8 = 0x82;
    pub const RELAY_NOT_REACHED: u8 = 0x83;
}

/// Reasons of `abort`.
pub mod reason {
    pub const CANCELLED: u8 = 0x01;
    pub const PROTOCOL: u8 = 0x02;
    pub const TIMEOUT: u8 = 0x03;
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum BleError {
    /// Not what the protocol allows here; the session ends.
    Protocol,
    /// The `reveal` does not match the commitment.
    Commitment,
    /// A sealed message does not open with the expected count.
    Decrypt,
    /// The other side's key is a low-order point.
    WeakKey,
    /// A message above [`MAX_MESSAGE`].
    TooLong,
}

/// Splits a message into fragments of at most `payload + 1` bytes.
pub fn fragments(message: &[u8], payload: usize) -> Vec<Vec<u8>> {
    let payload = payload.max(1);
    let chunks: Vec<&[u8]> = message.chunks(payload).collect();
    let last = chunks.len().saturating_sub(1);
    chunks
        .into_iter()
        .enumerate()
        .map(|(i, chunk)| {
            let mut f = Vec::with_capacity(chunk.len() + 1);
            f.push(u8::from(i == last));
            f.extend_from_slice(chunk);
            f
        })
        .collect()
}

/// Puts fragments back together.
#[derive(Default)]
pub struct Reassembler {
    buf: Vec<u8>,
}

impl Reassembler {
    /// The complete message once its last fragment arrived.
    pub fn push(&mut self, fragment: &[u8]) -> Result<Option<Vec<u8>>, BleError> {
        let (&flag, data) = fragment.split_first().ok_or(BleError::Protocol)?;
        if flag > 1 {
            return Err(BleError::Protocol);
        }
        if self.buf.len() + data.len() > MAX_MESSAGE {
            return Err(BleError::TooLong);
        }
        self.buf.extend_from_slice(data);
        if flag == 0 {
            return Ok(None);
        }
        let message = std::mem::take(&mut self.buf);
        if message.is_empty() {
            return Err(BleError::Protocol);
        }
        Ok(Some(message))
    }
}

/// Commitment of the phone to its key and random value.
pub fn commitment(phone_key: &[u8; 32], p: &[u8; 32]) -> [u8; 32] {
    sha256(&[b"lebenszeichen-ble-v1-commit", phone_key, p])
}

/// The six digits both sides show.
pub fn check_code(phone_key: &[u8; 32], sat_key: &[u8; 32], p: &[u8; 32], s: &[u8; 32]) -> String {
    six_digits(&sha256(&[
        b"lebenszeichen-ble-v1-code",
        phone_key,
        sat_key,
        p,
        s,
    ]))
}

/// What both sides know once the keys are exchanged.
struct Keys {
    phone_key: [u8; 32],
    sat_key: [u8; 32],
    p: [u8; 32],
    s: [u8; 32],
}

impl Keys {
    fn code(&self) -> String {
        check_code(&self.phone_key, &self.sat_key, &self.p, &self.s)
    }

    fn session_key(&self, own: &SecretKey, other: &[u8; 32]) -> Result<[u8; 32], BleError> {
        let shared = (MontgomeryPoint(*other) * own.to_scalar()).to_bytes();
        if shared == [0; 32] {
            return Err(BleError::WeakKey);
        }
        Ok(sha256(&[
            b"lebenszeichen-ble-v1-key",
            &shared,
            &self.phone_key,
            &self.sat_key,
            &self.p,
            &self.s,
        ]))
    }
}

fn nonce(direction: u8, count: u64) -> [u8; 24] {
    let mut n = [0; 24];
    n[0] = direction;
    n[1..9].copy_from_slice(&count.to_be_bytes());
    n
}

/// The sealed link after the key exchange: counts per direction.
struct Link {
    key: [u8; 32],
    own: u8,
    other: u8,
    sent: u64,
    received: u64,
}

impl Link {
    fn seal(&mut self, inner: &[u8]) -> Vec<u8> {
        let cipher = XSalsa20Poly1305::new(&self.key.into());
        let sealed = cipher
            .encrypt(&nonce(self.own, self.sent).into(), inner)
            .expect("in-memory encryption does not fail");
        self.sent += 1;
        let mut m = Vec::with_capacity(sealed.len() + 1);
        m.push(T_SEALED);
        m.extend_from_slice(&sealed);
        m
    }

    fn open(&mut self, message: &[u8]) -> Result<Vec<u8>, BleError> {
        let (&t, sealed) = message.split_first().ok_or(BleError::Protocol)?;
        if t != T_SEALED {
            return Err(BleError::Protocol);
        }
        let cipher = XSalsa20Poly1305::new(&self.key.into());
        let inner = cipher
            .decrypt(&nonce(self.other, self.received).into(), sealed)
            .map_err(|_| BleError::Decrypt)?;
        if inner.is_empty() {
            return Err(BleError::Protocol);
        }
        self.received += 1;
        Ok(inner)
    }
}

/// A status from the satellite.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Status {
    pub step: u8,
    pub detail: i8,
}

/// What the phone learns from a message of the satellite.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum PhoneEvent {
    /// The offer arrived: send the reveal, show the code.
    Offer {
        reveal: Vec<u8>,
        code: String,
        reader: [u8; 16],
        installed: bool,
    },
    Pressed,
    Status(Status),
    Abort(u8),
}

enum PhoneState {
    Committed,
    Linked(Link),
}

/// The full device's side.
pub struct PhoneSession {
    secret: SecretKey,
    p: [u8; 32],
    state: PhoneState,
    installed: bool,
    confirmed: bool,
    pressed: bool,
    sent_payload: bool,
}

impl PhoneSession {
    /// Starts a session; the returned message is the commit.
    pub fn start(rng: &mut impl CryptoRngCore) -> (Self, Vec<u8>) {
        let secret = SecretKey::generate(rng);
        let mut p = [0; 32];
        rng.fill_bytes(&mut p);
        let mut commit = vec![T_COMMIT];
        commit.extend_from_slice(&commitment(secret.public_key().as_bytes(), &p));
        let session = PhoneSession {
            secret,
            p,
            state: PhoneState::Committed,
            installed: false,
            confirmed: false,
            pressed: false,
            sent_payload: false,
        };
        (session, commit)
    }

    pub fn receive(&mut self, message: &[u8]) -> Result<PhoneEvent, BleError> {
        match &mut self.state {
            PhoneState::Committed => {
                if message.len() != 1 + 32 + 32 + 16 + 1 || message[0] != T_OFFER {
                    return Err(BleError::Protocol);
                }
                let sat_key: [u8; 32] = message[1..33].try_into().expect("length checked");
                let s: [u8; 32] = message[33..65].try_into().expect("length checked");
                let reader: [u8; 16] = message[65..81].try_into().expect("length checked");
                let installed = match message[81] {
                    0 => false,
                    1 => true,
                    _ => return Err(BleError::Protocol),
                };
                let keys = Keys {
                    phone_key: *self.secret.public_key().as_bytes(),
                    sat_key,
                    p: self.p,
                    s,
                };
                let key = keys.session_key(&self.secret, &sat_key)?;
                let mut reveal = vec![T_REVEAL];
                reveal.extend_from_slice(&keys.phone_key);
                reveal.extend_from_slice(&self.p);
                self.installed = installed;
                self.state = PhoneState::Linked(Link {
                    key,
                    own: FROM_PHONE,
                    other: FROM_SATELLITE,
                    sent: 0,
                    received: 0,
                });
                Ok(PhoneEvent::Offer {
                    reveal,
                    code: keys.code(),
                    reader,
                    installed,
                })
            }
            PhoneState::Linked(link) => {
                let inner = link.open(message)?;
                match (inner[0], &inner[1..]) {
                    (I_PRESSED, []) if !self.pressed => {
                        self.pressed = true;
                        Ok(PhoneEvent::Pressed)
                    }
                    (I_STATUS, [step, detail]) => Ok(PhoneEvent::Status(Status {
                        step: *step,
                        detail: *detail as i8,
                    })),
                    (I_ABORT, [reason]) => Ok(PhoneEvent::Abort(*reason)),
                    _ => Err(BleError::Protocol),
                }
            }
        }
    }

    fn link(&mut self) -> Result<&mut Link, BleError> {
        match &mut self.state {
            PhoneState::Linked(link) => Ok(link),
            PhoneState::Committed => Err(BleError::Protocol),
        }
    }

    /// The person confirmed the code on the phone.
    pub fn confirm(&mut self) -> Result<Vec<u8>, BleError> {
        if self.confirmed {
            return Err(BleError::Protocol);
        }
        let m = self.link()?.seal(&[I_CONFIRMED]);
        self.confirmed = true;
        Ok(m)
    }

    /// Whether both confirmations are in: the setup or WiFi may go out.
    pub fn ready(&self) -> bool {
        self.confirmed && self.pressed && !self.sent_payload
    }

    /// The setup for a satellite that is not installed, as messages of one
    /// part each, to be sent in order.
    pub fn setup(&mut self, setup: &[u8]) -> Result<Vec<Vec<u8>>, BleError> {
        let count = setup.len().div_ceil(SETUP_PART);
        if !self.ready() || self.installed || count == 0 || count > MAX_PARTS {
            return Err(BleError::Protocol);
        }
        let link = self.link()?;
        let messages = setup
            .chunks(SETUP_PART)
            .enumerate()
            .map(|(i, part)| {
                let mut inner = vec![I_SETUP];
                inner.extend_from_slice(&(i as u16).to_be_bytes());
                inner.extend_from_slice(&(count as u16).to_be_bytes());
                inner.extend_from_slice(part);
                link.seal(&inner)
            })
            .collect();
        self.sent_payload = true;
        Ok(messages)
    }

    /// A new WiFi for an installed satellite.
    pub fn wifi(&mut self, name: &str, password: &str) -> Result<Vec<u8>, BleError> {
        if !self.ready() || !self.installed || name.len() > 32 || password.len() > 64 {
            return Err(BleError::Protocol);
        }
        let mut inner = vec![I_WIFI, name.len() as u8];
        inner.extend_from_slice(name.as_bytes());
        inner.push(password.len() as u8);
        inner.extend_from_slice(password.as_bytes());
        let m = self.link()?.seal(&inner);
        self.sent_payload = true;
        Ok(m)
    }

    pub fn abort(&mut self, reason: u8) -> Result<Vec<u8>, BleError> {
        Ok(self.link()?.seal(&[I_ABORT, reason]))
    }
}

/// What the satellite learns from a message of the phone.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum SatEvent {
    /// Send this offer.
    Offer(Vec<u8>),
    /// The reveal matched: show this code.
    Code(String),
    Confirmed,
    /// A part of the setup arrived; more follow.
    Part,
    /// Install this setup (after both confirmations).
    Setup(Vec<u8>),
    /// Store this WiFi (after both confirmations).
    Wifi {
        name: Vec<u8>,
        password: Vec<u8>,
    },
    Abort(u8),
}

enum SatState {
    Waiting,
    Offered { commit: [u8; 32] },
    Linked(Link),
}

/// The satellite's side.
pub struct SatSession {
    secret: SecretKey,
    s: [u8; 32],
    reader: [u8; 16],
    installed: bool,
    state: SatState,
    confirmed: bool,
    pressed: bool,
    got_payload: bool,
    parts: Vec<u8>,
    next_part: u16,
    part_count: u16,
}

impl SatSession {
    pub fn new(rng: &mut impl CryptoRngCore, reader: [u8; 16], installed: bool) -> Self {
        let secret = SecretKey::generate(rng);
        let mut s = [0; 32];
        rng.fill_bytes(&mut s);
        SatSession {
            secret,
            s,
            reader,
            installed,
            state: SatState::Waiting,
            confirmed: false,
            pressed: false,
            got_payload: false,
            parts: Vec::new(),
            next_part: 0,
            part_count: 0,
        }
    }

    pub fn receive(&mut self, message: &[u8]) -> Result<SatEvent, BleError> {
        match &mut self.state {
            SatState::Waiting => {
                if message.len() != 33 || message[0] != T_COMMIT {
                    return Err(BleError::Protocol);
                }
                let commit = message[1..].try_into().expect("length checked");
                let mut offer = vec![T_OFFER];
                offer.extend_from_slice(self.secret.public_key().as_bytes());
                offer.extend_from_slice(&self.s);
                offer.extend_from_slice(&self.reader);
                offer.push(u8::from(self.installed));
                self.state = SatState::Offered { commit };
                Ok(SatEvent::Offer(offer))
            }
            SatState::Offered { commit } => {
                if message.len() != 65 || message[0] != T_REVEAL {
                    return Err(BleError::Protocol);
                }
                let phone_key: [u8; 32] = message[1..33].try_into().expect("length checked");
                let p: [u8; 32] = message[33..].try_into().expect("length checked");
                if commitment(&phone_key, &p) != *commit {
                    return Err(BleError::Commitment);
                }
                let keys = Keys {
                    phone_key,
                    sat_key: *self.secret.public_key().as_bytes(),
                    p,
                    s: self.s,
                };
                let key = keys.session_key(&self.secret, &phone_key)?;
                self.state = SatState::Linked(Link {
                    key,
                    own: FROM_SATELLITE,
                    other: FROM_PHONE,
                    sent: 0,
                    received: 0,
                });
                Ok(SatEvent::Code(keys.code()))
            }
            SatState::Linked(link) => {
                let inner = link.open(message)?;
                let ready = self.confirmed && self.pressed && !self.got_payload;
                match (inner[0], &inner[1..]) {
                    (I_CONFIRMED, []) if !self.confirmed => {
                        self.confirmed = true;
                        Ok(SatEvent::Confirmed)
                    }
                    (I_SETUP, [i0, i1, c0, c1, part @ ..])
                        if ready && !self.installed && !part.is_empty() =>
                    {
                        let index = u16::from_be_bytes([*i0, *i1]);
                        let count = u16::from_be_bytes([*c0, *c1]);
                        let first = index == 0 && self.next_part == 0;
                        if index != self.next_part
                            || count == 0
                            || usize::from(count) > MAX_PARTS
                            || (!first && count != self.part_count)
                            || part.len() > SETUP_PART
                        {
                            return Err(BleError::Protocol);
                        }
                        self.part_count = count;
                        self.parts.extend_from_slice(part);
                        self.next_part += 1;
                        if self.next_part < count {
                            return Ok(SatEvent::Part);
                        }
                        self.got_payload = true;
                        Ok(SatEvent::Setup(std::mem::take(&mut self.parts)))
                    }
                    (I_WIFI, rest) if ready && self.installed => {
                        let (name, password) = parse_wifi(rest)?;
                        self.got_payload = true;
                        Ok(SatEvent::Wifi { name, password })
                    }
                    (I_ABORT, [reason]) => Ok(SatEvent::Abort(*reason)),
                    _ => Err(BleError::Protocol),
                }
            }
        }
    }

    fn link(&mut self) -> Result<&mut Link, BleError> {
        match &mut self.state {
            SatState::Linked(link) => Ok(link),
            _ => Err(BleError::Protocol),
        }
    }

    /// The person pressed the button while the code was shown.
    pub fn press(&mut self) -> Result<Vec<u8>, BleError> {
        if self.pressed {
            return Err(BleError::Protocol);
        }
        let m = self.link()?.seal(&[I_PRESSED]);
        self.pressed = true;
        Ok(m)
    }

    pub fn status(&mut self, step: u8, detail: i8) -> Result<Vec<u8>, BleError> {
        Ok(self.link()?.seal(&[I_STATUS, step, detail as u8]))
    }

    pub fn abort(&mut self, reason: u8) -> Result<Vec<u8>, BleError> {
        Ok(self.link()?.seal(&[I_ABORT, reason]))
    }
}

fn parse_wifi(rest: &[u8]) -> Result<(Vec<u8>, Vec<u8>), BleError> {
    let (&n, rest) = rest.split_first().ok_or(BleError::Protocol)?;
    let n = usize::from(n);
    if n > 32 || rest.len() < n + 1 {
        return Err(BleError::Protocol);
    }
    let (name, rest) = rest.split_at(n);
    let (&m, password) = rest.split_first().ok_or(BleError::Protocol)?;
    if usize::from(m) > 64 || password.len() != usize::from(m) {
        return Err(BleError::Protocol);
    }
    if std::str::from_utf8(name).is_err() || std::str::from_utf8(password).is_err() {
        return Err(BleError::Protocol);
    }
    Ok((name.to_vec(), password.to_vec()))
}

#[cfg(test)]
mod tests {
    use rand_core::OsRng;

    use super::*;

    fn deliver(message: &[u8], payload: usize) -> Vec<u8> {
        let mut r = Reassembler::default();
        let frags = fragments(message, payload);
        let mut out = None;
        for f in &frags {
            out = r.push(f).unwrap();
        }
        out.unwrap()
    }

    /// Runs the key exchange; returns both sessions and the codes.
    fn linked(installed: bool) -> (PhoneSession, SatSession, String, String) {
        let (mut phone, commit) = PhoneSession::start(&mut OsRng);
        let mut sat = SatSession::new(&mut OsRng, [7; 16], installed);
        let SatEvent::Offer(offer) = sat.receive(&deliver(&commit, 20)).unwrap() else {
            panic!("offer");
        };
        let PhoneEvent::Offer {
            reveal,
            code,
            reader,
            installed: i,
        } = phone.receive(&offer).unwrap()
        else {
            panic!("offer event");
        };
        assert_eq!(reader, [7; 16]);
        assert_eq!(i, installed);
        let SatEvent::Code(sat_code) = sat.receive(&reveal).unwrap() else {
            panic!("code");
        };
        (phone, sat, code, sat_code)
    }

    #[test]
    fn a_setup_goes_through_after_both_confirmations() {
        let (mut phone, mut sat, code, sat_code) = linked(false);
        assert_eq!(code, sat_code);
        assert_eq!(code.len(), 6);
        // Nothing before both confirmed.
        assert_eq!(phone.setup(b"setup"), Err(BleError::Protocol));
        assert_eq!(
            sat.receive(&phone.confirm().unwrap()).unwrap(),
            SatEvent::Confirmed
        );
        assert_eq!(
            phone.receive(&sat.press().unwrap()).unwrap(),
            PhoneEvent::Pressed
        );
        assert!(phone.ready());
        let setup: Vec<u8> = (0..9000).map(|i| i as u8).collect();
        let messages = phone.setup(&setup).unwrap();
        assert_eq!(messages.len(), 45);
        let (last, rest) = messages.split_last().unwrap();
        for m in rest {
            assert!(m.len() <= 1 + 16 + 256);
            assert_eq!(sat.receive(&deliver(m, 180)).unwrap(), SatEvent::Part);
        }
        assert_eq!(
            sat.receive(&deliver(last, 180)).unwrap(),
            SatEvent::Setup(setup)
        );
        // Only once.
        assert!(phone.setup(b"again").is_err());
        let status = sat.status(step::RELAY_REACHED, 0).unwrap();
        assert_eq!(
            phone.receive(&status).unwrap(),
            PhoneEvent::Status(Status {
                step: step::RELAY_REACHED,
                detail: 0
            })
        );
    }

    #[test]
    fn the_satellite_refuses_a_payload_before_its_press() {
        let (mut phone, mut sat, _, _) = linked(true);
        sat.receive(&phone.confirm().unwrap()).unwrap();
        // A phone that skips waiting for the press.
        phone.pressed = true;
        let wifi = phone.wifi("Home", "secret").unwrap();
        assert_eq!(sat.receive(&wifi), Err(BleError::Protocol));
    }

    #[test]
    fn wifi_only_for_an_installed_satellite_and_setup_only_for_a_new_one() {
        let (mut phone, mut sat, _, _) = linked(true);
        sat.receive(&phone.confirm().unwrap()).unwrap();
        phone.receive(&sat.press().unwrap()).unwrap();
        assert!(phone.setup(b"x").is_err());
        let wifi = phone.wifi("Home", "secret").unwrap();
        assert_eq!(
            sat.receive(&wifi).unwrap(),
            SatEvent::Wifi {
                name: b"Home".to_vec(),
                password: b"secret".to_vec()
            }
        );
    }

    #[test]
    fn a_reveal_that_does_not_match_the_commitment_ends_it() {
        let (_, commit) = PhoneSession::start(&mut OsRng);
        let (mut other, _) = PhoneSession::start(&mut OsRng);
        let mut sat = SatSession::new(&mut OsRng, [1; 16], false);
        let SatEvent::Offer(offer) = sat.receive(&commit).unwrap() else {
            panic!()
        };
        let PhoneEvent::Offer { reveal, .. } = other.receive(&offer).unwrap() else {
            panic!()
        };
        assert_eq!(sat.receive(&reveal), Err(BleError::Commitment));
    }

    #[test]
    fn replayed_or_altered_sealed_messages_end_it() {
        let (mut phone, mut sat, _, _) = linked(false);
        let confirmed = phone.confirm().unwrap();
        sat.receive(&confirmed).unwrap();
        assert_eq!(sat.receive(&confirmed), Err(BleError::Decrypt));
        let mut pressed = sat.press().unwrap();
        pressed[5] ^= 1;
        assert_eq!(phone.receive(&pressed), Err(BleError::Decrypt));
    }

    #[test]
    fn fragments_are_checked() {
        let mut r = Reassembler::default();
        assert_eq!(r.push(&[]), Err(BleError::Protocol));
        assert_eq!(r.push(&[2, 1]), Err(BleError::Protocol));
        assert_eq!(r.push(&[1]), Err(BleError::Protocol));
        let mut r = Reassembler::default();
        let big = vec![0; MAX_MESSAGE + 1];
        let mut result = Ok(None);
        for f in fragments(&big, 500) {
            result = r.push(&f);
            if result.is_err() {
                break;
            }
        }
        assert_eq!(result, Err(BleError::TooLong));
    }

    #[test]
    fn a_low_order_key_ends_it() {
        let (mut phone, _) = PhoneSession::start(&mut OsRng);
        let mut offer = vec![T_OFFER];
        offer.extend_from_slice(&[0; 32]);
        offer.extend_from_slice(&[0; 32]);
        offer.extend_from_slice(&[0; 16]);
        offer.push(0);
        assert_eq!(phone.receive(&offer), Err(BleError::WeakKey));
    }
}
