//! The list of windows, from the compositor.
use std::os::{
    fd::{AsRawFd, RawFd},
    unix::net::UnixStream,
};
use wayland_client::{
    Connection, Dispatch, EventQueue, Proxy, QueueHandle, WEnum, event_created_child,
    globals::{GlobalListContents, registry_queue_init},
    protocol::{wl_output, wl_registry},
};
use wayland_protocols_wlr::foreign_toplevel::v1::client::{
    zwlr_foreign_toplevel_handle_v1 as wth, zwlr_foreign_toplevel_manager_v1 as wtm,
};

pub struct Window {
    handle: wth::ZwlrForeignToplevelHandleV1,
    pub app_id: String,
    pub activated: bool,
    minimized: bool,
}

impl Window {
    /// Not minimized (zwlr-foreign-toplevel does not expose window geometry).
    pub fn visible(&self, _all: &[Window]) -> bool {
        !self.minimized
    }
}

#[derive(Default)]
struct State {
    windows: Vec<Window>,
    changed: bool,
    list_changed: bool,
    mode: Option<(i32, i32, f64)>,
}

pub struct Client {
    pub pid: u32,
    /// Name of the socket, for programs that are started for the desktop.
    pub display: String,
    conn: Connection,
    queue: EventQueue<State>,
    state: State,
}

impl Client {
    pub fn connect(uid: u32) -> Option<Self> {
        let comp = crate::apps::compositor(uid)?;
        for e in std::fs::read_dir(format!("/run/user/{uid}")).ok()?.flatten() {
            let n = e.file_name().into_string().unwrap_or_default();
            if !n.starts_with("wayland-") || n.ends_with(".lock") {
                continue;
            }
            let Ok(s) = UnixStream::connect(e.path()) else { continue };
            // Other programs can have sockets with such names too.
            let mut c: libc::ucred = unsafe { std::mem::zeroed() };
            let mut l = size_of::<libc::ucred>() as u32;
            unsafe {
                libc::getsockopt(
                    s.as_raw_fd(),
                    libc::SOL_SOCKET,
                    libc::SO_PEERCRED,
                    (&raw mut c).cast(),
                    &mut l,
                )
            };
            if c.pid as u32 != comp {
                continue;
            }
            let conn = Connection::from_socket(s).ok()?;
            let (globals, queue) = registry_queue_init::<State>(&conn).ok()?;
            let qh = queue.handle();
            let state = State { changed: true, list_changed: true, ..Default::default() };
            // Sizes are only sent for outputs that this client knows.
            for g in globals.contents().clone_list().iter().filter(|g| g.interface == "wl_output") {
                globals.registry().bind::<wl_output::WlOutput, _, _>(g.name, 1, &qh, ());
            }
            let _: wtm::ZwlrForeignToplevelManagerV1 = globals.bind(&qh, 1..=3, ()).ok()?;
            return Some(Client { pid: comp, display: n, conn, queue, state });
        }
        None
    }

    pub fn fd(&self) -> RawFd {
        self.conn.backend().poll_fd().as_raw_fd()
    }

    /// Reads what is there without waiting. False: the compositor is gone.
    pub fn dispatch(&mut self) -> bool {
        loop {
            if self.queue.dispatch_pending(&mut self.state).is_err() || self.queue.flush().is_err() {
                return false;
            }
            let Some(g) = self.queue.prepare_read() else { continue };
            match g.read() {
                Ok(0) => return true,
                Ok(_) => {}
                Err(wayland_client::backend::WaylandError::Io(e))
                    if e.kind() == std::io::ErrorKind::WouldBlock => return true,
                Err(_) => return false,
            }
        }
    }

    pub fn take_changed(&mut self) -> bool {
        std::mem::take(&mut self.state.changed)
    }

    pub fn take_list_changed(&mut self) -> bool {
        std::mem::take(&mut self.state.list_changed)
    }

    /// Width, height and refresh rate of the screen.
    pub fn mode(&self) -> Option<(i32, i32, f64)> {
        self.state.mode
    }

    pub fn windows(&self) -> &[Window] {
        &self.state.windows
    }
}

impl Dispatch<wl_registry::WlRegistry, GlobalListContents> for State {
    fn event(
        _: &mut Self,
        r: &wl_registry::WlRegistry,
        e: wl_registry::Event,
        _: &GlobalListContents,
        _: &Connection,
        qh: &QueueHandle<Self>,
    ) {
        if let wl_registry::Event::Global { name, interface, .. } = e
            && interface == "wl_output"
        {
            r.bind::<wl_output::WlOutput, _, _>(name, 1, qh, ());
        }
    }
}

impl Dispatch<wl_output::WlOutput, ()> for State {
    fn event(
        s: &mut Self,
        _: &wl_output::WlOutput,
        e: wl_output::Event,
        _: &(),
        _: &Connection,
        _: &QueueHandle<Self>,
    ) {
        if let wl_output::Event::Mode { flags: WEnum::Value(f), width, height, refresh } = e
            && f.contains(wl_output::Mode::Current)
        {
            s.mode = Some((width, height, refresh as f64 / 1000.0));
        }
    }
}

impl Dispatch<wtm::ZwlrForeignToplevelManagerV1, ()> for State {
    fn event(
        s: &mut Self,
        _: &wtm::ZwlrForeignToplevelManagerV1,
        e: wtm::Event,
        _: &(),
        _: &Connection,
        _: &QueueHandle<Self>,
    ) {
        if let wtm::Event::Toplevel { toplevel } = e {
            s.windows.push(Window {
                handle: toplevel,
                app_id: String::new(),
                activated: false,
                minimized: false,
            });
            s.changed = true;
            s.list_changed = true;
        }
    }
    event_created_child!(State, wtm::ZwlrForeignToplevelManagerV1, [
        wtm::EVT_TOPLEVEL_OPCODE => (wth::ZwlrForeignToplevelHandleV1, ())
    ]);
}

impl Dispatch<wth::ZwlrForeignToplevelHandleV1, ()> for State {
    fn event(
        s: &mut Self,
        h: &wth::ZwlrForeignToplevelHandleV1,
        e: wth::Event,
        _: &(),
        _: &Connection,
        _: &QueueHandle<Self>,
    ) {
        let Some(i) = s.windows.iter().position(|w| w.handle.id() == h.id()) else { return };
        match e {
            wth::Event::AppId { app_id } if s.windows[i].app_id != app_id => {
                s.windows[i].app_id = app_id;
                s.changed = true;
                s.list_changed = true;
            }
            wth::Event::State { state } => {
                let has = |v: wth::State| {
                    state.chunks_exact(4).any(|b| b == (v as u32).to_ne_bytes())
                };
                let n = (has(wth::State::Activated), has(wth::State::Minimized));
                let w = &mut s.windows[i];
                if n != (w.activated, w.minimized) {
                    (w.activated, w.minimized) = n;
                    s.changed = true;
                }
            }
            wth::Event::Closed => {
                let w = s.windows.remove(i);
                w.handle.destroy();
                s.changed = true;
                s.list_changed = true;
            }
            _ => {}
        }
    }
}