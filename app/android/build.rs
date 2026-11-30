/// Commands implemented by the Kotlin class `LebenszeichenPlugin`.
///
/// The interface calls them as `plugin:lebenszeichen|<name>`; Tauri turns the
/// names into camel case before it looks up the Kotlin method.
const COMMANDS: &[&str] = &[
    "status",
    "register",
    "unregister",
    "refresh_requests",
    "request_notification_permission",
    "open_settings",
    "read_log",
    "clear_log",
    "scan_code",
    "share_text",
    "refresh_push",
    "ble_scan",
    "ble_connect",
    "ble_write",
    "ble_receive",
    "ble_close",
];

fn main() {
    tauri_plugin::Builder::new(COMMANDS)
        .android_path("kotlin")
        .build();
}
