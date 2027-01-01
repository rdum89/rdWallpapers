//! Talking to the running rdwallpapers and the Start-with-Windows value.

use std::ffi::c_void;
use std::iter::once;

use windows_sys::Win32::Foundation::{ERROR_FILE_NOT_FOUND, ERROR_SUCCESS, HWND};
use windows_sys::Win32::System::DataExchange::COPYDATASTRUCT;
use windows_sys::Win32::System::Registry::{
    RegDeleteKeyValueW, RegGetValueW, RegSetKeyValueW, HKEY_CURRENT_USER, REG_SZ, RRF_RT_REG_SZ,
};
use windows_sys::Win32::UI::Shell::{
    SHFileOperationW, FOF_ALLOWUNDO, FOF_NOCONFIRMATION, FOF_SILENT, FOF_WANTNUKEWARNING, FO_DELETE,
    SHFILEOPSTRUCTW,
};
use windows_sys::Win32::UI::WindowsAndMessaging::{
    FindWindowW, PostMessageW, RegisterWindowMessageW, SendMessageTimeoutW, SMTO_ABORTIFHUNG, WM_COPYDATA,
};

const PREVIEW_TAG: usize = 0x5750_4C31; // "WPL1", as in rdwallpapers
const ASSIGN_TAG: usize = 0x5750_4C32; // "WPL2": "<target>\n<path>"
const RUN_KEY: &str = r"Software\Microsoft\Windows\CurrentVersion\Run";
const RUN_VALUE: &str = "rdWallpapers";
const WRITER_MUTEX: &str = r"Local\rdWallpapers.DeckWriter.v1";
const SYNCHRONIZE: u32 = 0x0010_0000;

#[link(name = "kernel32")]
extern "system" {
    fn OpenMutexW(dwDesiredAccess: u32, bInheritHandle: i32, lpName: *const u16) -> *mut c_void;
    fn CloseHandle(hObject: *mut c_void) -> i32;
    fn GetVolumePathNameW(file: *const u16, volume: *mut u16, length: u32) -> i32;
    fn GetDriveTypeW(root: *const u16) -> u32;
}

fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(once(0)).collect()
}

fn daemon_window() -> Option<HWND> {
    let class = wide("rdWallpapers.Daemon.Window");
    let title = wide("rdWallpapers");
    let window = unsafe { FindWindowW(class.as_ptr(), title.as_ptr()) };
    (!window.is_null()).then_some(window)
}

pub fn running() -> bool {
    daemon_window().is_some()
}

/// True if rdwallpapers's tray window exists or its startup WriterLease mutex is already held.
pub fn active() -> bool {
    if running() {
        return true;
    }
    let name = wide(WRITER_MUTEX);
    let handle = unsafe { OpenMutexW(SYNCHRONIZE, 0, name.as_ptr()) };
    if !handle.is_null() {
        unsafe { CloseHandle(handle) };
        true
    } else {
        false
    }
}

fn post(message_name: &str, wparam: usize) -> bool {
    let Some(window) = daemon_window() else { return false };
    let name = wide(message_name);
    let message = unsafe { RegisterWindowMessageW(name.as_ptr()) };
    message != 0 && unsafe { PostMessageW(window, message, wparam, 0) } != 0
}

/// Asks the daemon to reread config.json and overrides.json.
pub fn reload() -> bool {
    post("rdWallpapers.Reload.v1", 0)
}

/// 1 previous, 2 play, 3 pause, 4 stop, 5 next, 6 reshuffle, 7 rescan.
pub fn command(code: u32) -> bool {
    (1..=7).contains(&code) && post("rdWallpapers.Command.v1", code as usize)
}

/// Asks the daemon to show one library picture now.
pub fn preview(path: &str) -> bool {
    let Some(window) = daemon_window() else { return false };
    let text = wide(path);
    let data = COPYDATASTRUCT {
        dwData: PREVIEW_TAG,
        cbData: (text.len() * 2) as u32,
        lpData: text.as_ptr() as *mut c_void,
    };
    let mut result: usize = 0;
    let sent = unsafe {
        SendMessageTimeoutW(window, WM_COPYDATA, 0, &data as *const _ as isize, SMTO_ABORTIFHUNG, 3000, &mut result)
    };
    sent != 0 && result != 0
}

/// Asks the daemon to apply one library picture to a specific monitor ID or "*span*".
pub fn assign(path: &str, target: &str) -> bool {
    let Some(window) = daemon_window() else { return false };
    let payload = format!("{target}\n{path}");
    let text = wide(&payload);
    let data = COPYDATASTRUCT {
        dwData: ASSIGN_TAG,
        cbData: (text.len() * 2) as u32,
        lpData: text.as_ptr() as *mut c_void,
    };
    let mut result: usize = 0;
    let sent = unsafe {
        SendMessageTimeoutW(window, WM_COPYDATA, 0, &data as *const _ as isize, SMTO_ABORTIFHUNG, 3000, &mut result)
    };
    sent != 0 && result != 0
}

/// The command line registered to start with Windows, if any.
pub fn run_value() -> Option<String> {
    let key = wide(RUN_KEY);
    let value = wide(RUN_VALUE);
    let mut buffer = vec![0u16; 1024];
    let mut size = (buffer.len() * 2) as u32;
    let status = unsafe {
        RegGetValueW(
            HKEY_CURRENT_USER,
            key.as_ptr(),
            value.as_ptr(),
            RRF_RT_REG_SZ,
            std::ptr::null_mut(),
            buffer.as_mut_ptr() as *mut c_void,
            &mut size,
        )
    };
    if status != ERROR_SUCCESS {
        return None;
    }
    let chars = (size as usize / 2).saturating_sub(1);
    Some(String::from_utf16_lossy(&buffer[..chars]))
}

/// Adds or removes the Run value for `daemon`.
pub fn set_start_with_windows(enabled: bool, daemon: &str) -> Result<(), String> {
    let key = wide(RUN_KEY);
    let value = wide(RUN_VALUE);
    if enabled {
        let command = wide(&format!("\"{daemon}\""));
        let status = unsafe {
            RegSetKeyValueW(
                HKEY_CURRENT_USER,
                key.as_ptr(),
                value.as_ptr(),
                REG_SZ,
                command.as_ptr() as *const c_void,
                (command.len() * 2) as u32,
            )
        };
        if status != ERROR_SUCCESS {
            return Err(format!("Cannot add rdWallpapers to Windows start-up (error {status})"));
        }
    } else {
        let status = unsafe { RegDeleteKeyValueW(HKEY_CURRENT_USER, key.as_ptr(), value.as_ptr()) };
        if status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND {
            return Err(format!("Cannot remove rdWallpapers from Windows start-up (error {status})"));
        }
    }
    Ok(())
}

/// Whether the drive holding `path` is a built-in one. Windows deletes files on USB sticks and network
/// folders for good instead of moving them to the Recycle Bin.
fn on_fixed_drive(path: &str) -> bool {
    const DRIVE_FIXED: u32 = 3;
    let mut root = vec![0u16; path.encode_utf16().count() + 2];
    unsafe {
        GetVolumePathNameW(wide(path).as_ptr(), root.as_mut_ptr(), root.len() as u32) != 0
            && GetDriveTypeW(root.as_ptr()) == DRIVE_FIXED
    }
}

/// Moves `path` to the Windows Recycle Bin. Refuses, or lets Windows ask first, when it would be deleted
/// for good instead.
pub fn move_to_recycle_bin(path: &std::path::Path, owner: isize) -> Result<(), String> {
    let raw = path.to_string_lossy();
    let clean: std::borrow::Cow<'_, str> = if let Some(unc) = raw.strip_prefix(r"\\?\UNC\") {
        std::borrow::Cow::Owned(format!(r"\\{unc}"))
    } else if let Some(local) = raw.strip_prefix(r"\\?\") {
        std::borrow::Cow::Borrowed(local)
    } else {
        raw
    };
    if !on_fixed_drive(&clean) {
        return Err("This drive has no Recycle Bin, so the picture was not deleted. You can delete it in File Explorer.".into());
    }
    let buf: Vec<u16> = clean.encode_utf16().chain([0, 0]).collect();
    let mut op: SHFILEOPSTRUCTW = unsafe { std::mem::zeroed() };
    op.hwnd = owner as _;
    op.wFunc = FO_DELETE;
    op.pFrom = buf.as_ptr();
    op.fFlags = (FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_WANTNUKEWARNING) as u16;
    let res = unsafe { SHFileOperationW(&mut op) };
    if res != 0 || op.fAnyOperationsAborted != 0 {
        return Err(format!("Could not move file to Recycle Bin (error {res}). It may be in use."));
    }
    Ok(())
}
