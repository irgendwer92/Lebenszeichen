//! Setting up a satellite over Bluetooth LE: the phone's side
//! (`wire-format.md`, "Setup over BLE").
//!
//! The Kotlin layer only carries bytes (`SatelliteBle.kt`); the session, its
//! keys and the fragments stay here. The window drives it: `ble_begin`
//! checks the form, `ble_start` gives the first message once connected,
//! `ble_data` takes each notification, `ble_confirm` the person's
//! confirmation of the code, and `ble_cancel` ends it early. Bytes travel
//! as hex between the three layers.
//!
//! A new satellite is registered with the reader from its offer only after
//! both confirmations, and removed again unless it reports that it reached
//! the relay.

use lz_client::relay::hex;
use lz_client::satellite::check_wifi;
use lz_core::ble::{BleError, PhoneEvent, PhoneSession, Reassembler, fragments, step};
use rand_core::OsRng;
use serde::Serialize;
use tokio::sync::Mutex;

use crate::commands::{AppState, path, run, text};
use crate::lang;

/// The session in progress, if any.
#[derive(Default)]
pub struct BleState(Mutex<Option<Session>>);

enum Mode {
    /// A satellite that is not set up yet.
    New { name: String },
    /// A new WiFi for this installed satellite.
    Wifi { reader: [u8; 16] },
}

struct Session {
    mode: Mode,
    wifi_name: String,
    wifi_password: String,
    phone: Option<PhoneSession>,
    reassembler: Reassembler,
    /// Payload bytes per fragment, from the MTU.
    payload: usize,
    reader: Option<[u8; 16]>,
    confirmed: bool,
    pressed: bool,
    /// A new satellite was registered under `reader`.
    registered: bool,
    /// The setup or WiFi went out.
    sent: bool,
}

/// What the window does next.
#[derive(Default, Serialize)]
pub struct BleStep {
    /// Fragments to write, in order, as hex.
    send: Vec<String>,
    /// The check code, once the offer arrived.
    code: Option<String>,
    /// The satellite's button was pressed.
    pressed: bool,
    /// The setup or WiFi went out.
    sent: bool,
    /// A status step of the satellite (`ble::step`).
    step: Option<u8>,
    /// The satellite reached the relay: done.
    done: bool,
    /// The session ended with this text.
    error: Option<String>,
    /// Lines of the core, such as contacts the satellite did not get.
    lines: Vec<String>,
}

fn unhex(text: &str) -> Option<Vec<u8>> {
    if !text.len().is_multiple_of(2) {
        return None;
    }
    (0..text.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(text.get(i..i + 2)?, 16).ok())
        .collect()
}

fn t(id: &str, args: &[(&str, String)]) -> String {
    let args: Vec<_> = args.iter().map(|(k, v)| (*k, v.as_str().into())).collect();
    lang::texts().text(id, &args)
}

impl Session {
    fn frames(&self, message: &[u8]) -> Vec<String> {
        fragments(message, self.payload)
            .iter()
            .map(|f| hex(f))
            .collect()
    }

    fn phone(&mut self) -> Result<&mut PhoneSession, String> {
        self.phone.as_mut().ok_or_else(|| text("app-ble-protocol"))
    }
}

/// Checks the form before scanning: the name and WiFi of a new satellite
/// (`name`), or the WiFi for the installed satellite with `reader` (hex).
#[tauri::command]
pub async fn ble_begin(
    app_state: tauri::State<'_, AppState>,
    state: tauri::State<'_, BleState>,
    name: Option<String>,
    reader: Option<String>,
    wifi_name: String,
    wifi_password: String,
) -> Result<(), String> {
    let mode = match (name, reader) {
        (Some(name), None) => {
            let (n, w, p) = (name.clone(), wifi_name.clone(), wifi_password.clone());
            run(path(&app_state), async move |ctx| {
                ctx.check_new_satellite(&n, &w, &p).map(drop)
            })
            .await?;
            Mode::New { name }
        }
        (None, Some(reader)) => {
            check_wifi(lang::texts(), &wifi_name, &wifi_password).map_err(|e| e.to_string())?;
            let reader: [u8; 16] = unhex(&reader)
                .and_then(|r| r.try_into().ok())
                .ok_or_else(|| text("app-ble-protocol"))?;
            Mode::Wifi { reader }
        }
        _ => return Err(text("app-ble-protocol")),
    };
    *state.0.lock().await = Some(Session {
        mode,
        wifi_name,
        wifi_password,
        phone: None,
        reassembler: Reassembler::default(),
        payload: 20,
        reader: None,
        confirmed: false,
        pressed: false,
        registered: false,
        sent: false,
    });
    Ok(())
}

/// Connected with this MTU: the first message, the commit.
#[tauri::command]
pub async fn ble_start(state: tauri::State<'_, BleState>, mtu: u16) -> Result<BleStep, String> {
    let mut guard = state.0.lock().await;
    let session = guard.as_mut().ok_or_else(|| text("app-ble-protocol"))?;
    // ATT header 3 bytes, our fragment header 1.
    session.payload = usize::from(mtu.clamp(23, 517)) - 4;
    let (phone, commit) = PhoneSession::start(&mut OsRng);
    session.phone = Some(phone);
    session.reassembler = Reassembler::default();
    Ok(BleStep {
        send: session.frames(&commit),
        ..BleStep::default()
    })
}

/// A notification from the satellite.
#[tauri::command]
pub async fn ble_data(
    app_state: tauri::State<'_, AppState>,
    state: tauri::State<'_, BleState>,
    fragment: String,
) -> Result<BleStep, String> {
    let mut guard = state.0.lock().await;
    let Some(session) = guard.as_mut() else {
        return Ok(BleStep::default());
    };
    let outcome = receive(session, &app_state, &fragment).await;
    finish(&mut guard, &app_state, outcome).await
}

/// The person confirmed the code on the phone.
#[tauri::command]
pub async fn ble_confirm(
    app_state: tauri::State<'_, AppState>,
    state: tauri::State<'_, BleState>,
) -> Result<BleStep, String> {
    let mut guard = state.0.lock().await;
    let session = guard.as_mut().ok_or_else(|| text("app-ble-protocol"))?;
    let outcome = async {
        let message = session
            .phone()?
            .confirm()
            .map_err(|_| text("app-ble-protocol"))?;
        session.confirmed = true;
        let mut out = BleStep {
            send: session.frames(&message),
            ..BleStep::default()
        };
        if session.pressed {
            payload(session, &app_state, &mut out).await?;
        }
        Ok(out)
    }
    .await;
    finish(&mut guard, &app_state, outcome).await
}

/// Ends the session: cancelled, timed out or disconnected. Gives the abort
/// to send if the connection is still there, and removes a new satellite
/// that did not come up.
#[tauri::command]
pub async fn ble_cancel(
    app_state: tauri::State<'_, AppState>,
    state: tauri::State<'_, BleState>,
    reason: u8,
) -> Result<BleStep, String> {
    let mut guard = state.0.lock().await;
    let Some(mut session) = guard.take() else {
        return Ok(BleStep::default());
    };
    let mut out = BleStep::default();
    if let Some(message) = session.phone.as_mut().and_then(|p| p.abort(reason).ok()) {
        out.send = session.frames(&message);
    }
    out.lines = unregister(&session, &app_state).await;
    Ok(out)
}

async fn receive(
    session: &mut Session,
    app_state: &tauri::State<'_, AppState>,
    fragment: &str,
) -> Result<BleStep, String> {
    let fragment = unhex(fragment).ok_or_else(|| text("app-ble-protocol"))?;
    let message = match session.reassembler.push(&fragment) {
        Ok(Some(message)) => message,
        Ok(None) => return Ok(BleStep::default()),
        Err(_) => return Err(text("app-ble-protocol")),
    };
    let event = session.phone()?.receive(&message).map_err(|e| match e {
        BleError::Commitment | BleError::Decrypt | BleError::WeakKey => text("app-ble-security"),
        _ => text("app-ble-protocol"),
    })?;
    let mut out = BleStep::default();
    match event {
        PhoneEvent::Offer {
            reveal,
            code,
            reader,
            installed,
        } => {
            match (&session.mode, installed) {
                (Mode::New { .. }, true) => return Err(text("app-ble-installed")),
                (Mode::Wifi { .. }, false) => return Err(text("app-ble-not-installed")),
                (Mode::Wifi { reader: wanted }, true) if *wanted != reader => {
                    return Err(text("app-ble-wrong-satellite"));
                }
                _ => {}
            }
            session.reader = Some(reader);
            out.send = session.frames(&reveal);
            out.code = Some(code);
        }
        PhoneEvent::Pressed => {
            session.pressed = true;
            out.pressed = true;
            if session.confirmed {
                payload(session, app_state, &mut out).await?;
            }
        }
        PhoneEvent::Status(status) => {
            out.step = Some(status.step);
            match status.step {
                step::RELAY_REACHED => out.done = true,
                step::STORED | step::WIFI_CONNECTED => {}
                step::SETUP_REFUSED => {
                    return Err(t(
                        "app-ble-refused",
                        &[("detail", status.detail.to_string())],
                    ));
                }
                step::WIFI_FAILED => {
                    return Err(text(match status.detail {
                        1 => "app-ble-wifi-password",
                        2 => "app-ble-wifi-not-found",
                        _ => "app-ble-wifi-failed",
                    }));
                }
                step::RELAY_NOT_REACHED => return Err(text("app-ble-relay")),
                _ => return Err(text("app-ble-protocol")),
            }
        }
        PhoneEvent::Abort(_) => return Err(text("app-ble-aborted")),
    }
    Ok(out)
}

/// Both confirmed: registers a new satellite and sends its setup, or sends
/// the WiFi.
async fn payload(
    session: &mut Session,
    app_state: &tauri::State<'_, AppState>,
    out: &mut BleStep,
) -> Result<(), String> {
    let reader = session.reader.ok_or_else(|| text("app-ble-protocol"))?;
    let messages = match &session.mode {
        Mode::New { name } => {
            let (n, w, p) = (
                name.clone(),
                session.wifi_name.clone(),
                session.wifi_password.clone(),
            );
            let reply = run(path(app_state), async move |ctx| {
                ctx.add_satellite(&n, Some(reader), &w, &p).await
            })
            .await?;
            session.registered = true;
            out.lines = reply.lines;
            let bytes = reply.value.bytes;
            session
                .phone()?
                .setup(&bytes)
                .map_err(|_| text("app-ble-protocol"))?
        }
        Mode::Wifi { .. } => {
            let (w, p) = (session.wifi_name.clone(), session.wifi_password.clone());
            vec![
                session
                    .phone()?
                    .wifi(&w, &p)
                    .map_err(|_| text("app-ble-protocol"))?,
            ]
        }
    };
    session.wifi_password.clear();
    for message in messages {
        out.send.extend(session.frames(&message));
    }
    session.sent = true;
    out.sent = true;
    Ok(())
}

/// Ends the session on an error or when done; on an error, says why, sends
/// the abort if it can and removes a new satellite that did not come up.
async fn finish(
    guard: &mut Option<Session>,
    app_state: &tauri::State<'_, AppState>,
    outcome: Result<BleStep, String>,
) -> Result<BleStep, String> {
    match outcome {
        Ok(out) if out.done => {
            *guard = None;
            Ok(out)
        }
        Ok(out) => Ok(out),
        Err(error) => {
            let Some(mut session) = guard.take() else {
                return Ok(BleStep {
                    error: Some(error),
                    ..BleStep::default()
                });
            };
            let mut out = BleStep::default();
            if let Some(message) = session
                .phone
                .as_mut()
                .and_then(|p| p.abort(lz_core::ble::reason::PROTOCOL).ok())
            {
                out.send = session.frames(&message);
            }
            out.lines = unregister(&session, app_state).await;
            out.error = Some(match session.mode {
                _ if session.registered => format!("{error} {}", text("app-ble-removed")),
                Mode::Wifi { .. } if session.sent => {
                    format!("{error} {}", text("app-ble-wifi-kept"))
                }
                _ => error,
            });
            Ok(out)
        }
    }
}

/// Removes a new satellite that was registered but did not come up.
async fn unregister(session: &Session, app_state: &tauri::State<'_, AppState>) -> Vec<String> {
    let (true, Some(reader)) = (session.registered, session.reader) else {
        return Vec::new();
    };
    let reader = hex(&reader);
    match run(path(app_state), async move |ctx| {
        ctx.remove_device_by_reader(&reader).await
    })
    .await
    {
        Ok(reply) => reply.lines,
        Err(error) => vec![error],
    }
}
