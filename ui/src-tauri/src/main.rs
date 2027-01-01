//! rdwallpapers-ui: the rdWallpapers settings window.
//!
//! It reads what rdwallpapers writes (status.json, cache\library.json, cache\thumbs\), writes only
//! config.json and overrides.json, and asks the running daemon to act. Everything stays in
//! the install folder: data\ is next to this exe, and WebView2 keeps its profile in data\webview.
//! Set RDWALLPAPERS_NO_REGISTRY=1 to leave the Start-with-Windows value alone (used by test copies).

#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod daemon;
mod window;

use serde::Serialize;
use serde_json::Value;
use std::fs;
use std::io::{ErrorKind, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::Mutex;
use std::thread::sleep;
use std::time::Duration;

static PICKER_OPEN: AtomicBool = AtomicBool::new(false);
static SAVE_LOCK: Mutex<()> = Mutex::new(());
static TEMP_SEQ: AtomicU64 = AtomicU64::new(1);

fn install_dir() -> PathBuf {
    std::env::current_exe()
        .ok()
        .and_then(|exe| exe.parent().map(Path::to_path_buf))
        .unwrap_or_else(|| PathBuf::from("."))
}

fn data_dir() -> PathBuf {
    install_dir().join("data")
}

fn daemon_exe() -> PathBuf {
    install_dir().join("rdwallpapers.exe")
}

/// Reads a JSON file. Missing: None. Damaged: an error, and the file is left as it is.
/// Retries briefly on Windows sharing violations while rdwallpapers replaces the file.
fn read_json(path: &Path) -> Result<Option<Value>, String> {
    for attempt in 1.. {
        match fs::read(path) {
            Ok(bytes) => {
                return serde_json::from_slice(&bytes).map(Some).map_err(|error| {
                    format!(
                        "{} cannot be read: {error}",
                        path.file_name().unwrap_or_default().to_string_lossy()
                    )
                });
            }
            Err(error) if error.kind() == ErrorKind::NotFound => return Ok(None),
            Err(error)
                if attempt < 6
                    && (error.kind() == ErrorKind::PermissionDenied
                        || matches!(error.raw_os_error(), Some(5 | 32 | 33))) =>
            {
                sleep(Duration::from_millis(20));
            }
            Err(error) => return Err(format!("{}: {error}", path.display())),
        }
    }
    unreachable!()
}

/// Reads a JSON object file. Missing: None. Non-object or damaged: an error.
fn read_json_object(path: &Path) -> Result<Option<Value>, String> {
    match read_json(path)? {
        Some(value) if value.is_object() => Ok(Some(value)),
        Some(_) => Err(format!(
            "{} cannot be read: expected a JSON object",
            path.file_name().unwrap_or_default().to_string_lossy()
        )),
        None => Ok(None),
    }
}

/// Writes through a unique temporary file, then replaces the target. A reader (the daemon) can hold
/// the old file for a moment, so this retries for about a second.
fn write_json(path: &Path, value: &Value) -> Result<(), String> {
    let mut text = serde_json::to_string_pretty(value).map_err(|error| error.to_string())?;
    text.push('\n');
    fs::create_dir_all(path.parent().unwrap_or(Path::new("."))).map_err(|error| error.to_string())?;
    let seq = TEMP_SEQ.fetch_add(1, Ordering::Relaxed);
    let file_name = path.file_name().and_then(|n| n.to_str()).unwrap_or("data.json");
    let temp = path.with_file_name(format!("{file_name}.{}.{seq}.tmp", std::process::id()));
    // On the disk before it replaces the old file, so a power cut cannot leave an empty one.
    fs::File::create(&temp)
        .and_then(|mut file| file.write_all(text.as_bytes()).and_then(|()| file.sync_all()))
        .map_err(|error| {
            let _ = fs::remove_file(&temp);
            format!("Cannot write {}: {error}", temp.display())
        })?;
    for attempt in 1.. {
        match fs::rename(&temp, path) {
            Ok(()) => return Ok(()),
            Err(error)
                if attempt < 20
                    && (error.kind() == ErrorKind::PermissionDenied
                        || matches!(error.raw_os_error(), Some(5 | 32 | 33))) =>
            {
                sleep(Duration::from_millis(50))
            }
            Err(error) => {
                let _ = fs::remove_file(&temp);
                return Err(format!("Cannot replace {}: {error}", path.display()));
            }
        }
    }
    unreachable!()
}

#[derive(Serialize)]
struct Snapshot {
    version: &'static str,
    data_dir: String,
    daemon_found: bool,
    running: bool,
    start_with_windows: Option<bool>,
    config: Option<Value>,
    config_error: Option<String>,
    overrides: Option<Value>,
    overrides_error: Option<String>,
    status: Option<Value>,
    library: Option<Vec<Value>>,
    thumbs: Option<Value>,
    /// How many pictures have been handled so far, and out of how many (absent in an old index).
    thumbs_done: Option<u64>,
    thumbs_total: Option<u64>,
}

#[derive(Serialize)]
struct Live {
    running: bool,
    status: Option<Value>,
}

fn split(result: Result<Option<Value>, String>) -> (Option<Value>, Option<String>) {
    match result {
        Ok(value) => (value, None),
        Err(error) => (None, Some(error)),
    }
}

#[tauri::command]
async fn load() -> Result<Snapshot, String> {
    tauri::async_runtime::spawn_blocking(move || {
        let data = data_dir();
        let (config, config_error) = split(read_json_object(&data.join("config.json")));
        let (overrides, overrides_error) = split(read_json_object(&data.join("overrides.json")));
        // Sample the published revision before reading the caches it describes.
        let status = read_json(&data.join("status.json")).ok().flatten();
        let library = read_json(&data.join("cache").join("library.json"))
            .ok()
            .flatten()
            .and_then(|value| value.get("items").and_then(Value::as_array).cloned());
        let index = read_json(&data.join("cache").join("thumbs").join("index.json")).ok().flatten();
        let count = |key: &str| index.as_ref().and_then(|value| value.get(key)).and_then(Value::as_u64);
        let (thumbs_done, thumbs_total) = (count("done"), count("total"));
        let thumbs =
            index.as_ref().and_then(|value| value.get("items")).filter(|items| items.is_object()).cloned();
        let start_with_windows = if std::env::var_os("RDWALLPAPERS_NO_REGISTRY").is_none() {
            let wanted_run = format!("\"{}\"", daemon_exe().display());
            Some(daemon::run_value().is_some_and(|value| value.eq_ignore_ascii_case(&wanted_run)))
        } else {
            None
        };
        Snapshot {
            version: env!("CARGO_PKG_VERSION"),
            data_dir: data.display().to_string(),
            daemon_found: daemon_exe().is_file(),
            running: daemon::running(),
            start_with_windows,
            config,
            config_error,
            overrides,
            overrides_error,
            status,
            library,
            thumbs,
            thumbs_done,
            thumbs_total,
        }
    })
    .await
    .map_err(|error| error.to_string())
}

#[tauri::command]
async fn live() -> Result<Live, String> {
    tauri::async_runtime::spawn_blocking(move || Live {
        running: daemon::running(),
        status: read_json(&data_dir().join("status.json")).ok().flatten(),
    })
    .await
    .map_err(|error| error.to_string())
}

fn is_valid_thumb_name(name: &str) -> bool {
    name.len() == 21
        && name.starts_with('t')
        && (name.ends_with(".jpg") || name.ends_with(".png"))
        && name[1..17].bytes().all(|b| b.is_ascii_hexdigit())
}

fn serve_thumbnail(request: tauri::http::Request<Vec<u8>>) -> tauri::http::Response<Vec<u8>> {
    let raw_path = request.uri().path().trim_start_matches('/');
    if !is_valid_thumb_name(raw_path) {
        return tauri::http::Response::builder()
            .status(400)
            .header("Content-Type", "text/plain")
            .body(b"Invalid thumbnail name".to_vec())
            .unwrap();
    }
    match fs::read(data_dir().join("cache").join("thumbs").join(raw_path)) {
        Ok(bytes) => tauri::http::Response::builder()
            .status(200)
            .header("Content-Type", if raw_path.ends_with(".jpg") { "image/jpeg" } else { "image/png" })
            .header("Cache-Control", "public, max-age=31536000, immutable")
            .body(bytes)
            .unwrap(),
        Err(_) => tauri::http::Response::builder()
            .status(404)
            .header("Content-Type", "text/plain")
            .body(b"Not found".to_vec())
            .unwrap(),
    }
}

/// A damaged file is never overwritten.
fn refuse_if_damaged(path: &Path) -> Result<(), String> {
    read_json_object(path).map(|_| ())
}

fn write_overrides(overrides: Value) -> Result<(), String> {
    let path = data_dir().join("overrides.json");
    refuse_if_damaged(&path)?;
    write_json(&path, &overrides)
}

/// Writes both settings files, updates the Start-with-Windows value and asks the daemon to reload.
/// Returns whether a running daemon was told.
#[tauri::command]
async fn save(config: Value, overrides: Value, rescan: Option<bool>, notify: Option<bool>) -> Result<bool, String> {
    tauri::async_runtime::spawn_blocking(move || {
        let _guard = SAVE_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        let data = data_dir();
        let config_path = data.join("config.json");
        refuse_if_damaged(&config_path)?;
        write_overrides(overrides)?;
        write_json(&config_path, &config)?;
        let start = config.get("start_with_windows").and_then(Value::as_bool).unwrap_or(true);
        if std::env::var_os("RDWALLPAPERS_NO_REGISTRY").is_none() && daemon_exe().is_file() {
            let wanted = daemon_exe().display().to_string();
            let wanted_quoted = format!("\"{wanted}\"");
            let registered = daemon::run_value();
            let current = registered.as_deref().is_some_and(|value| value.eq_ignore_ascii_case(&wanted_quoted));
            if start != current || (!start && registered.is_some()) {
                daemon::set_start_with_windows(start, &wanted)?;
            }
        }
        Ok(if rescan.unwrap_or(false) {
            daemon::command(7)
        } else if notify.unwrap_or(true) {
            daemon::reload()
        } else {
            true
        })
    })
    .await
    .map_err(|error| error.to_string())?
}

#[tauri::command]
fn command(code: u32) -> bool {
    daemon::command(code)
}

#[tauri::command]
async fn preview(path: String) -> Result<bool, String> {
    tauri::async_runtime::spawn_blocking(move || daemon::preview(&path))
        .await
        .map_err(|error| error.to_string())
}

#[tauri::command]
async fn assign(path: String, target: String) -> Result<bool, String> {
    tauri::async_runtime::spawn_blocking(move || daemon::assign(&path, &target))
        .await
        .map_err(|error| error.to_string())
}

#[derive(Serialize)]
struct Accent {
    dark: String,
    light: String,
}

/// The accent colour chosen in Windows, in the shades Windows itself uses on dark and light windows.
#[tauri::command]
async fn accent() -> Option<Accent> {
    use windows::UI::ViewManagement::{UIColorType, UISettings};
    tauri::async_runtime::spawn_blocking(|| {
        let settings = UISettings::new().ok()?;
        let shade = |kind| {
            settings.GetColorValue(kind).ok().map(|colour| format!("#{:02x}{:02x}{:02x}", colour.R, colour.G, colour.B))
        };
        Some(Accent { dark: shade(UIColorType::AccentLight2)?, light: shade(UIColorType::AccentDark1)? })
    })
    .await
    .ok()
    .flatten()
}

fn is_inside_folder(file: &Path, folder: &Path) -> bool {
    let Ok(canon_folder) = fs::canonicalize(folder) else {
        return false;
    };
    let file_str = file.to_string_lossy().to_lowercase();
    let mut folder_str = canon_folder.to_string_lossy().to_lowercase();
    if !folder_str.ends_with('\\') {
        folder_str.push('\\');
    }
    file_str.starts_with(&folder_str)
}

#[tauri::command]
async fn delete_wallpaper(window: tauri::WebviewWindow, path: String) -> Result<bool, String> {
    let owner = window.hwnd().ok().map(|h| h.0 as isize).unwrap_or(0);
    tauri::async_runtime::spawn_blocking(move || {
        let config = read_json_object(&data_dir().join("config.json"))?;
        let folders: Vec<String> = config
            .as_ref()
            .and_then(|c| c.get("library_folders"))
            .and_then(Value::as_array)
            .map(|arr| arr.iter().filter_map(Value::as_str).map(String::from).collect())
            .unwrap_or_default();
        let canon = fs::canonicalize(Path::new(&path))
            .map_err(|error| format!("Cannot access file: {error}"))?;
        if !canon.is_file() {
            return Err("Target is not a file.".into());
        }
        // The examples that come with the app are in the library too.
        let examples = install_dir().join("wallpapers");
        if !is_inside_folder(&canon, &examples) && !folders.iter().any(|folder| is_inside_folder(&canon, Path::new(folder))) {
            return Err("Refused to delete a file outside the wallpapers folder.".into());
        }
        daemon::move_to_recycle_bin(&canon, owner)?;
        Ok(daemon::command(7))
    })
    .await
    .map_err(|error| error.to_string())?
}

#[tauri::command]
fn start_daemon() -> Result<(), String> {
    if daemon::active() {
        return Ok(());
    }
    let exe = daemon_exe();
    if !exe.is_file() {
        return Err(format!("{} is missing", exe.display()));
    }
    std::process::Command::new(&exe)
        .arg("--daemon")
        .current_dir(install_dir())
        .spawn()
        .map(|_| ())
        .map_err(|error| format!("Cannot start rdWallpapers: {error}"))
}

#[repr(C)]
struct Guid {
    data1: u32,
    data2: u16,
    data3: u16,
    data4: [u8; 8],
}

#[repr(C)]
struct IUnknownVtbl {
    query_interface: unsafe extern "system" fn(*mut std::ffi::c_void, *const Guid, *mut *mut std::ffi::c_void) -> i32,
    add_ref: unsafe extern "system" fn(*mut std::ffi::c_void) -> u32,
    release: unsafe extern "system" fn(*mut std::ffi::c_void) -> u32,
}

#[repr(C)]
struct IShellItemVtbl {
    base: IUnknownVtbl,
    bind_to_handler: *const std::ffi::c_void,
    get_parent: *const std::ffi::c_void,
    get_display_name: unsafe extern "system" fn(*mut IShellItem, u32, *mut *mut u16) -> i32,
}

#[repr(C)]
struct IShellItem {
    vtbl: *const IShellItemVtbl,
}

#[repr(C)]
struct IFileOpenDialogVtbl {
    base: IUnknownVtbl,
    show: unsafe extern "system" fn(*mut IFileOpenDialog, *mut std::ffi::c_void) -> i32,
    set_file_types: *const std::ffi::c_void,
    set_file_type_index: *const std::ffi::c_void,
    get_file_type_index: *const std::ffi::c_void,
    advise: *const std::ffi::c_void,
    unadvise: *const std::ffi::c_void,
    set_options: unsafe extern "system" fn(*mut IFileOpenDialog, u32) -> i32,
    get_options: unsafe extern "system" fn(*mut IFileOpenDialog, *mut u32) -> i32,
    set_default_folder: unsafe extern "system" fn(*mut IFileOpenDialog, *mut IShellItem) -> i32,
    set_folder: unsafe extern "system" fn(*mut IFileOpenDialog, *mut IShellItem) -> i32,
    get_folder: *const std::ffi::c_void,
    get_current_selection: *const std::ffi::c_void,
    set_file_name: *const std::ffi::c_void,
    get_file_name: *const std::ffi::c_void,
    set_title: unsafe extern "system" fn(*mut IFileOpenDialog, *const u16) -> i32,
    set_ok_button_label: *const std::ffi::c_void,
    set_file_name_label: *const std::ffi::c_void,
    get_result: unsafe extern "system" fn(*mut IFileOpenDialog, *mut *mut IShellItem) -> i32,
}

#[repr(C)]
struct IFileOpenDialog {
    vtbl: *const IFileOpenDialogVtbl,
}

#[link(name = "ole32")]
extern "system" {
    fn CoInitializeEx(pv_reserved: *mut std::ffi::c_void, dw_co_init: u32) -> i32;
    fn CoUninitialize();
    fn CoCreateInstance(
        rclsid: *const Guid,
        p_unk_outer: *mut std::ffi::c_void,
        dw_cls_context: u32,
        riid: *const Guid,
        ppv: *mut *mut std::ffi::c_void,
    ) -> i32;
    fn CoTaskMemFree(pv: *mut std::ffi::c_void);
}

#[link(name = "shell32")]
extern "system" {
    fn SHCreateItemFromParsingName(
        psz_path: *const u16,
        pbc: *mut std::ffi::c_void,
        riid: *const Guid,
        ppv: *mut *mut std::ffi::c_void,
    ) -> i32;
    fn SHGetKnownFolderItem(
        rfid: *const Guid,
        dw_flags: u32,
        h_token: *mut std::ffi::c_void,
        riid: *const Guid,
        ppv: *mut *mut std::ffi::c_void,
    ) -> i32;
}

fn pick_folder_com(owner_hwnd: isize, initial: Option<String>) -> Result<Option<String>, String> {
    const COINIT_APARTMENTTHREADED: u32 = 0x2;
    const COINIT_DISABLE_OLE1DDE: u32 = 0x4;
    const CLSCTX_INPROC_SERVER: u32 = 0x1;
    const FOS_PICKFOLDERS: u32 = 0x0000_0020;
    const FOS_FORCEFILESYSTEM: u32 = 0x0000_0040;
    const FOS_PATHMUSTEXIST: u32 = 0x0000_0800;
    const SIGDN_FILESYSPATH: u32 = 0x8005_8000;
    const HRESULT_CANCELLED: i32 = 0x8007_04C7u32 as i32;
    const RPC_E_CHANGED_MODE: i32 = 0x8001_0106u32 as i32;

    const CLSID_FILE_OPEN_DIALOG: Guid = Guid {
        data1: 0xDC1C5A9C,
        data2: 0xE88A,
        data3: 0x4DDE,
        data4: [0xA5, 0xA1, 0x60, 0xF8, 0x2A, 0x20, 0xAE, 0xF7],
    };
    const IID_IFILE_OPEN_DIALOG: Guid = Guid {
        data1: 0xD57C7288,
        data2: 0xD4AD,
        data3: 0x4768,
        data4: [0xBE, 0x02, 0x9D, 0x96, 0x95, 0x32, 0xD9, 0x60],
    };
    const IID_ISHELL_ITEM: Guid = Guid {
        data1: 0x43826D1E,
        data2: 0xE718,
        data3: 0x42EE,
        data4: [0xBC, 0x55, 0xA1, 0xE2, 0x61, 0xC3, 0x7B, 0xFE],
    };
    const FOLDERID_PICTURES: Guid = Guid {
        data1: 0x33E28130,
        data2: 0x4E1E,
        data3: 0x4676,
        data4: [0x83, 0x5A, 0x98, 0x39, 0x5C, 0x3B, 0xC3, 0xBB],
    };

    struct ComUninit(bool);
    impl Drop for ComUninit {
        fn drop(&mut self) {
            if self.0 {
                unsafe { CoUninitialize() };
            }
        }
    }

    struct ComRelease(*mut std::ffi::c_void);
    impl Drop for ComRelease {
        fn drop(&mut self) {
            if !self.0.is_null() {
                unsafe {
                    let vtbl = *(self.0 as *const *const IUnknownVtbl);
                    ((*vtbl).release)(self.0);
                }
            }
        }
    }

    unsafe {
        let init_hr = CoInitializeEx(std::ptr::null_mut(), COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if init_hr < 0 && init_hr != RPC_E_CHANGED_MODE {
            return Err(format!("Cannot initialize folder picker (HRESULT 0x{:08X})", init_hr as u32));
        }
        let _com_guard = ComUninit(init_hr >= 0);

        let mut raw_dlg: *mut std::ffi::c_void = std::ptr::null_mut();
        let hr = CoCreateInstance(
            &CLSID_FILE_OPEN_DIALOG,
            std::ptr::null_mut(),
            CLSCTX_INPROC_SERVER,
            &IID_IFILE_OPEN_DIALOG,
            &mut raw_dlg,
        );
        if hr < 0 || raw_dlg.is_null() {
            return Err(format!("Cannot open folder picker (HRESULT 0x{:08X})", hr as u32));
        }
        let _dlg_guard = ComRelease(raw_dlg);
        let dlg = raw_dlg as *mut IFileOpenDialog;
        let vtbl = &*(*dlg).vtbl;

        let mut opts: u32 = 0;
        let _ = (vtbl.get_options)(dlg, &mut opts);
        let _ = (vtbl.set_options)(dlg, opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);

        let title: Vec<u16> = "Choose your wallpapers folder".encode_utf16().chain([0]).collect();
        let _ = (vtbl.set_title)(dlg, title.as_ptr());

        let mut folder_item: *mut std::ffi::c_void = std::ptr::null_mut();
        if let Some(dir) = initial.filter(|d| !d.is_empty() && Path::new(d).is_dir()) {
            let wide: Vec<u16> = dir.encode_utf16().chain([0]).collect();
            let _ = SHCreateItemFromParsingName(wide.as_ptr(), std::ptr::null_mut(), &IID_ISHELL_ITEM, &mut folder_item);
        }
        if folder_item.is_null() {
            let _ = SHGetKnownFolderItem(&FOLDERID_PICTURES, 0, std::ptr::null_mut(), &IID_ISHELL_ITEM, &mut folder_item);
        }
        if !folder_item.is_null() {
            let _folder_guard = ComRelease(folder_item);
            let _ = (vtbl.set_folder)(dlg, folder_item as *mut IShellItem);
        }

        let show_hr = (vtbl.show)(dlg, owner_hwnd as *mut std::ffi::c_void);
        if show_hr == HRESULT_CANCELLED {
            return Ok(None);
        }
        if show_hr < 0 {
            return Err(format!("Folder picker failed (HRESULT 0x{:08X})", show_hr as u32));
        }

        let mut result_item: *mut IShellItem = std::ptr::null_mut();
        let res_hr = (vtbl.get_result)(dlg, &mut result_item);
        if res_hr < 0 || result_item.is_null() {
            return Err(format!("Cannot read chosen folder (HRESULT 0x{:08X})", res_hr as u32));
        }
        let _res_guard = ComRelease(result_item as *mut std::ffi::c_void);

        let mut psz_path: *mut u16 = std::ptr::null_mut();
        let name_hr = ((*(*result_item).vtbl).get_display_name)(result_item, SIGDN_FILESYSPATH, &mut psz_path);
        if name_hr < 0 || psz_path.is_null() {
            return Err(format!("Cannot read folder path (HRESULT 0x{:08X})", name_hr as u32));
        }
        let mut len = 0usize;
        while *psz_path.add(len) != 0 {
            len += 1;
        }
        let slice = std::slice::from_raw_parts(psz_path, len);
        let selected = String::from_utf16_lossy(slice);
        CoTaskMemFree(psz_path as *mut std::ffi::c_void);
        Ok(if selected.is_empty() { None } else { Some(selected) })
    }
}

/// Native Windows IFileOpenDialog folder picker (runs off the UI thread with no child process).
#[tauri::command]
async fn pick_folder(window: tauri::WebviewWindow, initial: Option<String>) -> Result<Option<String>, String> {
    if PICKER_OPEN.swap(true, Ordering::AcqRel) {
        return Ok(None);
    }
    struct Guard;
    impl Drop for Guard {
        fn drop(&mut self) {
            PICKER_OPEN.store(false, Ordering::Release);
        }
    }
    let _guard = Guard;
    let owner_hwnd = window.hwnd().ok().map(|h| h.0 as isize).unwrap_or(0);
    tauri::async_runtime::spawn_blocking(move || pick_folder_com(owner_hwnd, initial))
        .await
        .map_err(|error| error.to_string())?
}

fn main() {
    let Some(_only_window) = window::claim_or_show_existing() else { return };
    if tauri::webview_version().is_err() {
        window::offer_webview2();
        return;
    }
    let webview = data_dir().join("webview");
    let _ = fs::create_dir_all(&webview);
    if daemon_exe().is_file() && !daemon::active() {
        let _ = start_daemon();
    }
    tauri::Builder::default()
        .register_asynchronous_uri_scheme_protocol("thumb", |_ctx, request, responder| {
            // Off the window's thread, so scrolling stays smooth while thumbnails are read.
            tauri::async_runtime::spawn_blocking(move || responder.respond(serve_thumbnail(request)));
        })
        .setup(move |app| {
            let place = window::Place::read();
            let main = tauri::WebviewWindowBuilder::new(app, "main", tauri::WebviewUrl::App("index.html".into()))
                .title("rdWallpapers")
                .window_classname(window::CLASS)
                .inner_size(1160.0, 780.0)
                // Small enough for a laptop screen at 150% or more.
                .min_inner_size(760.0, 480.0)
                .prevent_overflow()
                .center()
                .zoom_hotkeys_enabled(true)
                .maximized(place.as_ref().is_some_and(|place| place.maximized))
                .visible(false)
                .data_directory(webview.clone())
                .build()?;
            if let Some(place) = place {
                place.restore(&main);
            }
            window::sharpen_icon(&main, main.scale_factor().unwrap_or(1.0));
            let this = main.clone();
            main.on_window_event(move |event| match event {
                tauri::WindowEvent::CloseRequested { .. } => window::Place::remember(&this),
                // Moved to a screen with another scale.
                tauri::WindowEvent::ScaleFactorChanged { scale_factor, .. } => window::sharpen_icon(&this, *scale_factor),
                _ => {}
            });
            Ok(())
        })
        .invoke_handler(tauri::generate_handler![load, live, accent, save, command, preview, assign, delete_wallpaper, start_daemon, pick_folder])
        .run(tauri::generate_context!())
        .expect("rdWallpapers Settings could not start");
}
