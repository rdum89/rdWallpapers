//! The settings window itself: only one at a time, and where it was last.

use std::iter::once;
use std::thread::sleep;
use std::time::Duration;

use serde::{Deserialize, Serialize};
use tauri::{PhysicalPosition, PhysicalSize, WebviewWindow};
use windows_sys::Win32::Foundation::{CloseHandle, GetLastError, ERROR_ALREADY_EXISTS, HANDLE};
use windows_sys::Win32::System::Threading::CreateMutexW;
use windows_sys::Win32::UI::WindowsAndMessaging::{
    FindWindowW, IsIconic, IsWindowVisible, MessageBoxW, SetForegroundWindow, ShowWindow, IDYES, MB_ICONINFORMATION,
    MB_YESNO, SW_RESTORE, SW_SHOWNORMAL,
};
use windows_sys::Win32::UI::Shell::ShellExecuteW;

/// Unlike the title, this is not shared with the daemon's window.
pub const CLASS: &str = "rdWallpapers.Settings.Window";
const MUTEX: &str = r"Local\rdWallpapers.Settings.v1";

fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(once(0)).collect()
}

/// Held while this is the one settings window.
pub struct Claim(HANDLE);

impl Drop for Claim {
    fn drop(&mut self) {
        unsafe { CloseHandle(self.0) };
    }
}

/// The claim, or None after bringing the window that is already open to the front.
pub fn claim_or_show_existing() -> Option<Claim> {
    let name = wide(MUTEX);
    let class = wide(CLASS);
    // The other window may still be opening, or just closing, so look for up to three seconds.
    for _ in 0..30 {
        let handle = unsafe { CreateMutexW(std::ptr::null(), 0, name.as_ptr()) };
        let taken = unsafe { GetLastError() } == ERROR_ALREADY_EXISTS;
        if !taken || handle.is_null() {
            return Some(Claim(handle));
        }
        unsafe { CloseHandle(handle) };
        let open = unsafe { FindWindowW(class.as_ptr(), std::ptr::null()) };
        // It is hidden until its page is ready, and shows itself then.
        if !open.is_null() && unsafe { IsWindowVisible(open) } != 0 {
            unsafe {
                if IsIconic(open) != 0 {
                    ShowWindow(open, SW_RESTORE);
                }
                SetForegroundWindow(open);
            }
            return None;
        }
        sleep(Duration::from_millis(100));
    }
    None
}

/// Some Windows 10 PCs do not have the Microsoft component that draws this window.
pub fn offer_webview2() {
    // Microsoft's own link to the small WebView2 installer.
    let link = wide("https://go.microsoft.com/fwlink/p/?LinkId=2124703");
    let title = wide("rdWallpapers");
    let text = wide(
        "rdWallpapers needs a free Microsoft component called WebView2 to show its window, and it is not on this PC.\n\n\
         Download it from Microsoft now? Run the downloaded file, then open rdWallpapers again.",
    );
    unsafe {
        if MessageBoxW(std::ptr::null_mut(), text.as_ptr(), title.as_ptr(), MB_YESNO | MB_ICONINFORMATION) == IDYES {
            ShellExecuteW(
                std::ptr::null_mut(),
                wide("open").as_ptr(),
                link.as_ptr(),
                std::ptr::null(),
                std::ptr::null(),
                SW_SHOWNORMAL,
            );
        }
    }
}

/// data\window.json, in physical pixels.
#[derive(Serialize, Deserialize, Clone)]
pub struct Place {
    x: i32,
    y: i32,
    width: u32,
    height: u32,
    pub maximized: bool,
}

impl Place {
    fn file() -> std::path::PathBuf {
        crate::data_dir().join("window.json")
    }

    pub fn read() -> Option<Self> {
        serde_json::from_slice(&std::fs::read(Self::file()).ok()?).ok()
    }

    /// Puts the window back, unless the screen it was on is gone.
    pub fn restore(&self, window: &WebviewWindow) {
        if self.maximized || self.width == 0 || self.height == 0 {
            return;
        }
        let (x, y) = (i64::from(self.x) + i64::from(self.width) / 2, i64::from(self.y) + 20);
        let screen = window.available_monitors().unwrap_or_default().into_iter().find(|monitor| {
            let (at, size) = (monitor.position(), monitor.size());
            let (left, top) = (i64::from(at.x), i64::from(at.y));
            x >= left && x < left + i64::from(size.width) && y >= top && y < top + i64::from(size.height)
        });
        if let Some(screen) = screen {
            // The screen may have a lower resolution than last time.
            let work = screen.work_area();
            let (width, height) = (self.width.min(work.size.width), self.height.min(work.size.height));
            // Position first: moving to a screen with another scale also resizes the window.
            let _ = window.set_position(PhysicalPosition::new(self.x, self.y));
            let _ = window.set_size(PhysicalSize::new(width, height));
        }
    }

    pub fn remember(window: &WebviewWindow) {
        if window.is_minimized().unwrap_or(false) {
            return;
        }
        let maximized = window.is_maximized().unwrap_or(false);
        let place = if maximized {
            // Keep the size to go back to.
            let before = Self::read().unwrap_or(Self { x: 0, y: 0, width: 0, height: 0, maximized });
            Self { maximized, ..before }
        } else {
            let (Ok(at), Ok(size)) = (window.outer_position(), window.inner_size()) else { return };
            Self { x: at.x, y: at.y, width: size.width, height: size.height, maximized }
        };
        if let Ok(value) = serde_json::to_value(place) {
            let _ = crate::write_json(&Self::file(), &value);
        }
    }
}
