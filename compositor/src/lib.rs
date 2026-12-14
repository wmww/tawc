use std::ffi::c_void;
use std::os::fd::{FromRawFd, OwnedFd};
use std::sync::{Condvar, Mutex};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{OnceLock, mpsc};
use std::time::Duration;

use jni::JNIEnv;
use jni::objects::{GlobalRef, JClass, JObject, JObjectArray, JString, JValue};
use jni::sys::{jboolean, jint, jlong, jobject};
use jni::JavaVM;
use log::info;

use wayland_server::Display;

#[cfg(feature = "gfxstream")]
mod ahb_export;
mod activation;
mod ando;
mod app_paths;
#[cfg(feature = "gfxstream")]
mod bridge;
mod egl_android;
#[cfg(feature = "gfxstream")]
mod gfxstream_present;
mod gl_import;
mod host;
mod pointer_emulation;
mod protocol;
mod remote_jni;
mod wlegl;
mod clipboard;
mod compositor;
mod cursor;
mod desktop;
mod render;
mod placement;
mod scale;
mod event_loop;
mod input;
mod keymap;
mod launch;
mod launch_match;
mod icon_cache;
mod launcher;
mod text_input;
mod vsync;
mod xwayland;

use compositor::TawcState;
use host::{ActivityId, SurfaceEvent};
use render::LazyRenderState;
use scale::OutputScale;

/// Global flag shared between JNI calls to signal shutdown.
static RUNNING: AtomicBool = AtomicBool::new(false);

/// Cached JavaVM for reverse JNI calls from the compositor thread.
static JAVA_VM: OnceLock<JavaVM> = OnceLock::new();

/// Cached global ref to NativeBridge class for reverse JNI callbacks.
static NATIVE_BRIDGE_CLASS: OnceLock<GlobalRef> = OnceLock::new();

type StateQueryResponse = mpsc::Sender<String>;

/// Global sender for state query requests. Replaced each time the compositor restarts.
static STATE_QUERY_SENDER: Mutex<Option<smithay::reexports::calloop::channel::Sender<StateQueryResponse>>> = Mutex::new(None);

/// Fds handed over by `ExternalWaylandService` (Binder fd passing), plus
/// the running compositor's calloop sender. One mutex so a start cannot
/// miss an fd queued concurrently. The queue holds fds that arrived with
/// no compositor thread; `nativeStartCompositor` drains it.
static EXTERNAL_CLIENTS: Mutex<(
    Option<smithay::reexports::calloop::channel::Sender<OwnedFd>>,
    Vec<OwnedFd>,
)> = Mutex::new((None, Vec::new()));

/// Cap on fds waiting for a compositor thread. Beyond this `openClient`
/// refuses (the client sees EOF) rather than growing without bound.
const EXTERNAL_CLIENTS_MAX_PENDING: usize = 32;

/// Compositor thread lifecycle. Native state is the truth; Kotlin follows
/// it (`nativeStartCompositor`'s return value, `onCompositorStopped`).
/// `Running` lasts until the thread has dropped everything, so a start
/// never overlaps the previous run's teardown.
#[derive(Clone, Copy, PartialEq, Eq)]
enum Phase {
    Idle,
    Running,
}

struct Lifecycle {
    phase: Mutex<Phase>,
    changed: Condvar,
}

static LIFECYCLE: Lifecycle = Lifecycle {
    phase: Mutex::new(Phase::Idle),
    changed: Condvar::new(),
};

/// Drop every JNI→compositor channel sender. The event loop does this
/// while it is still alive: a calloop sender pings its loop on drop and
/// logs a warning if the loop is already gone.
pub(crate) fn clear_senders() {
    *STATE_QUERY_SENDER.lock().unwrap() = None;
    EXTERNAL_CLIENTS.lock().unwrap().0 = None;
    clipboard::clear_clipboard_sender();
    host::clear_surface_event_sender();
    input::clear_senders();
    text_input::clear_text_input_sender();
}

/// Activation holder: block while a compositor thread exists.
pub(crate) fn wait_until_idle() {
    let mut phase = LIFECYCLE.phase.lock().unwrap();
    while *phase != Phase::Idle {
        phase = LIFECYCLE.changed.wait(phase).unwrap();
    }
}

/// Activation holder: wait for a requested start to happen.
pub(crate) fn wait_until_running(timeout: Duration) -> bool {
    let deadline = std::time::Instant::now() + timeout;
    let mut phase = LIFECYCLE.phase.lock().unwrap();
    while *phase != Phase::Running {
        let left = deadline.saturating_duration_since(std::time::Instant::now());
        if left.is_zero() {
            return false;
        }
        phase = LIFECYCLE.changed.wait_timeout(phase, left).unwrap().0;
    }
    true
}

pub(crate) fn compositor_running() -> bool {
    *LIFECYCLE.phase.lock().unwrap() == Phase::Running
}

/// Debug pin (`compositor-hold`): an idle compositor stays up.
static DEBUG_HOLD: AtomicBool = AtomicBool::new(false);

/// Event loop: nothing is connected any more. Stops the compositor unless
/// pinned; decided under the lifecycle lock so it cannot cross a start
/// that would report "already running".
pub(crate) fn stop_if_unpinned() -> bool {
    let _phase = LIFECYCLE.phase.lock().unwrap();
    if DEBUG_HOLD.load(Ordering::SeqCst) {
        return false;
    }
    RUNNING.store(false, Ordering::SeqCst);
    true
}

/// Longest a start or stop waits for a previous run to finish tearing down.
const TEARDOWN_TIMEOUT: Duration = Duration::from_secs(5);

/// Block until the compositor thread is fully gone. False on timeout.
fn wait_for_idle<'a>(
    mut phase: std::sync::MutexGuard<'a, Phase>,
) -> (std::sync::MutexGuard<'a, Phase>, bool) {
    let deadline = std::time::Instant::now() + TEARDOWN_TIMEOUT;
    while *phase != Phase::Idle {
        let left = deadline.saturating_duration_since(std::time::Instant::now());
        if left.is_zero() {
            return (phase, false);
        }
        phase = LIFECYCLE.changed.wait_timeout(phase, left).unwrap().0;
    }
    (phase, true)
}

/// android_logger + panic hook setup shared by every JNI entry point
/// that can be the first native call in the process
/// (`nativeStartCompositor` from the service, `nativeStartAndoBroker`
/// from `TawcApplication.onCreate`). Both are idempotent.
fn init_native_logging() {
    android_logger::init_once(
        android_logger::Config::default()
            .with_max_level(log::LevelFilter::Debug)
            .with_tag("tawc-native")
            // Dependencies are noisy below warn: smithay's gles backend
            // traces every frame, smithay::input logs every keystroke /
            // focus change, and the jni crate logs every thread
            // attach/detach (one per reverse-JNI call, i.e. per tap).
            // Default everything to warn and keep only our crate at debug.
            .with_filter(
                android_logger::FilterBuilder::new()
                    .parse("warn,compositor=debug,russh=error")
                    .build(),
            ),
    );
    // The default Rust panic handler writes to stderr, which Bionic
    // routes to /dev/null for app processes — so a panic in a native
    // thread vanishes silently and is misdiagnosed as a hang. Route
    // panics through `error!` (i.e. android_logger / logcat).
    //
    // Then: abort, with one exception. The compositor is the only
    // thing this process is for, so a panic there is fatal and we'd
    // rather show up as a clean SIGABRT with a useful message than
    // leave the JVM running on a dead native worker. The ando broker
    // threads (`ando-*`) instead unwind into their per-connection
    // `catch_unwind` — a malformed request must not take down the app.
    // Remote access (`tawc-remote*`) likewise: tokio contains a panic to
    // its task, and the agent thread catches the rest.
    static PANIC_HOOK: OnceLock<()> = OnceLock::new();
    PANIC_HOOK.get_or_init(|| {
        std::panic::set_hook(Box::new(|info| {
            let location = info.location()
                .map(|l| format!("{}:{}", l.file(), l.line()))
                .unwrap_or_else(|| "<unknown>".into());
            let msg = info.payload()
                .downcast_ref::<&'static str>().copied()
                .or_else(|| info.payload().downcast_ref::<String>().map(|s| s.as_str()))
                .unwrap_or("<non-string panic payload>");
            let thread = std::thread::current();
            let name = thread.name().unwrap_or("<unnamed>");
            log::error!("panic in thread {} at {}: {}", name, location, msg);
            if !name.starts_with("ando-") && !name.starts_with("tawc-remote") {
                std::process::abort();
            }
        }));
    });
}

/// Cache the JavaVM and NativeBridge class on the first JNI call so the
/// compositor thread can do reverse-JNI from any thread later.
fn cache_jni_globals(env: &mut JNIEnv) {
    if JAVA_VM.get().is_none() {
        match env.get_java_vm() {
            Ok(vm) => { let _ = JAVA_VM.set(vm); }
            Err(e) => log::error!("Failed to get JavaVM: {}", e),
        }
    }
    if NATIVE_BRIDGE_CLASS.get().is_none() {
        if let Ok(class) = env.find_class("me/phie/tawc/compositor/NativeBridge") {
            let obj = JObject::from(class);
            if let Ok(global) = env.new_global_ref(&obj) {
                let _ = NATIVE_BRIDGE_CLASS.set(global);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// JNI: compositor lifecycle (CompositorService)
// ---------------------------------------------------------------------------

/// Start the compositor thread. Idempotent: returns false if one is
/// already running, true if this call spawned it (the caller then re-seeds
/// per-run state). A previous run that is still tearing down is waited
/// for first, so a fast restart never ends with no compositor.
///
/// The compositor sets up its Wayland display and listening socket up
/// front (EGL context + GlesRenderer come up beside that on a helper
/// thread), then enters its event loop with no `OutputHost`s.
/// `nativeRegisterActivitySurface` adds hosts later.
///
/// `display_width_px`/`display_height_px` are the Android panel metrics.
/// They seed the advertised output mode so clients that connect before any
/// Activity exists still see a display; the first host registration
/// replaces them with the real Activity surface size.
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeStartCompositor(
    mut env: JNIEnv,
    _class: JClass,
    output_scale: f32,
    display_width_px: jint,
    display_height_px: jint,
    xwayland: jboolean,
    pointer_emulation: jint,
) -> jboolean {
    init_native_logging();
    cache_jni_globals(&mut env);
    app_paths::init_from_env();
    // The compositor accepts on the holder's listener.
    activation::start(xwayland != 0);

    let mut phase = LIFECYCLE.phase.lock().unwrap();
    if *phase == Phase::Running && RUNNING.load(Ordering::SeqCst) {
        return 0;
    }
    // Running with RUNNING cleared: the old thread is on its way out.
    let (guard, idle) = wait_for_idle(phase);
    phase = guard;
    if !idle {
        log::error!("nativeStartCompositor: previous compositor thread never exited");
        return 0;
    }
    *phase = Phase::Running;
    RUNNING.store(true, Ordering::SeqCst);
    drop(phase);
    LIFECYCLE.changed.notify_all();

    info!("nativeStartCompositor: spawning compositor thread");

    // gfxstream-bridge kumquat listener runs as a sibling thread of
    // the calloop event loop. The patched rutabaga fork initializes
    // gfxstream itself only after the first client connects. See
    // notes/gfxstream-bridge.md.
    //
    // The AHB export hook must be installed BEFORE the kumquat
    // thread can serve a RESOURCE_CREATE_BLOB — the hook is what
    // dispatches an AHB into a dmabuf fd the chroot can mmap (for
    // host-visible memory) or ignore (for swapchain images, where
    // the protocol still wants an fd but the chroot doesn't read it).
    // Sequencing as (install hook, then spawn thread) makes the race
    // impossible.
    //
    // One thread for the life of the process: it has no per-compositor
    // state, and nothing can stop it while it blocks in `Kumquat::run`.
    #[cfg(feature = "gfxstream")]
    {
        static KUMQUAT: std::sync::Once = std::sync::Once::new();
        KUMQUAT.call_once(|| {
            info!("nativeStartCompositor: spawning kumquat thread");
            ahb_export::install_hook();
            bridge::spawn();
        });
    }

    // Create the channels here, BEFORE the compositor thread starts,
    // so JNI calls (especially `nativeRegisterActivitySurface`) can
    // immediately enqueue events. The calloop channel is durable —
    // events queue until the compositor thread plugs the receiver
    // into its loop. Without this, the very first `surfaceCreated`
    // (which fires within milliseconds of `bindService`) would race
    // the compositor thread's `create_*_channel` calls and silently
    // drop.
    let touch_channel = input::create_touch_channel();
    let pointer_channel = input::create_pointer_channel();
    let text_input_channel = text_input::create_text_input_channel();
    let clipboard_channel = clipboard::create_clipboard_channel();
    let surface_event_channel = host::create_surface_event_channel();
    let (state_query_sender, state_query_channel) =
        smithay::reexports::calloop::channel::channel();
    *STATE_QUERY_SENDER.lock().unwrap() = Some(state_query_sender);

    // Same durability rule for externally supplied client fds (Binder fd
    // passing). Adopt whatever arrived while no compositor ran, then leave
    // the sender installed so `nativeAdoptClientFd` delivers directly.
    let (external_sender, external_channel) =
        smithay::reexports::calloop::channel::channel::<OwnedFd>();
    {
        let mut slot = EXTERNAL_CLIENTS.lock().unwrap();
        slot.0 = Some(external_sender);
        let pending = std::mem::take(&mut slot.1);
        let sender = slot.0.as_ref().unwrap();
        for fd in pending {
            // A dead channel means this run is already exiting; the
            // client sees EOF and reconnects.
            let _ = sender.send(fd);
        }
    }

    let initial_scale = sanitize_output_scale(output_scale as f64).unwrap_or(DEFAULT_OUTPUT_SCALE);
    let initial_physical_size = (display_width_px, display_height_px);
    let initial_xwayland = xwayland != 0;
    let initial_pointer_emulation = pointer_emulation::Mode::from_index(pointer_emulation)
        .unwrap_or(pointer_emulation::Mode::Hover);
    std::thread::spawn(move || {
        if let Err(e) = run_compositor(
            touch_channel,
            pointer_channel,
            text_input_channel,
            clipboard_channel,
            surface_event_channel,
            state_query_channel,
            external_channel,
            initial_scale,
            initial_physical_size,
            initial_xwayland,
            initial_pointer_emulation,
        ) {
            log::error!("Compositor failed: {}", e);
        }
        clear_senders();
        // `run_compositor` has returned, so everything it owned is
        // dropped: only now may a restart begin.
        RUNNING.store(false, Ordering::SeqCst);
        *LIFECYCLE.phase.lock().unwrap() = Phase::Idle;
        LIFECYCLE.changed.notify_all();
        info!("Compositor thread exited");
        call_native_bridge_void("onCompositorStopped", "()V", &[]);
    });
    1
}

/// Take one end of a client socketpair from `ExternalWaylandService`
/// (Binder fd passing). The Java caller has already `detachFd()`d it, so
/// this call owns it. With no compositor running the fd is queued and
/// Kotlin is asked to start one; `nativeStartCompositor` drains the queue.
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeAdoptClientFd(
    mut env: JNIEnv,
    _class: JClass,
    fd: jint,
) -> jboolean {
    init_native_logging();
    cache_jni_globals(&mut env);

    // SAFETY: ParcelFileDescriptor.detachFd() transferred ownership.
    let fd = unsafe { OwnedFd::from_raw_fd(fd) };

    {
        let mut slot = EXTERNAL_CLIENTS.lock().unwrap();
        if let Some(sender) = slot.0.as_ref() {
            // A failed send means this run is already exiting; the client
            // sees EOF and reconnects.
            return sender.send(fd).is_ok() as jboolean;
        }
        if slot.1.len() >= EXTERNAL_CLIENTS_MAX_PENDING {
            return 0;
        }
        slot.1.push(fd);
    }

    crate::call_native_bridge_void("onActivationRequested", "()V", &[]);
    1
}

/// Read the peer uid of a connected Unix socket fd, or -1 if the kernel
/// will not report it. Used by `ExternalWaylandService` to authenticate
/// the `startService` path, where AMS delivers the start and
/// `Binder.getCallingUid()` is TAWC itself.
///
/// A socketpair's peer credentials are the credentials of the process
/// that created the pair, so the Termux launcher — which creates it in
/// its own process — is reported correctly even though the later Binder
/// transaction comes from AMS.
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativePeerUid(
    _env: JNIEnv,
    _class: JClass,
    fd: jint,
) -> jint {
    if fd < 0 {
        return -1;
    }
    let mut cred = libc::ucred { pid: 0, uid: 0, gid: 0 };
    let mut len = std::mem::size_of::<libc::ucred>() as libc::socklen_t;
    // SAFETY: `fd` is borrowed, not consumed; `cred`/`len` are valid
    // out-parameters of the sizes getsockopt expects.
    let rc = unsafe {
        libc::getsockopt(
            fd,
            libc::SOL_SOCKET,
            libc::SO_PEERCRED,
            &mut cred as *mut libc::ucred as *mut libc::c_void,
            &mut len,
        )
    };
    if rc != 0 {
        return -1;
    }
    cred.uid as jint
}

/// Bind the process-lifetime Wayland/X11 sockets and start watching them
/// for the first connection. Needs the `TAWC_*` path env. Idempotent.
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeStartActivation(
    mut env: JNIEnv,
    _class: JClass,
    xwayland: jboolean,
) {
    init_native_logging();
    cache_jni_globals(&mut env);
    app_paths::init_from_env();
    activation::start(xwayland != 0);
}

/// Debug builds: pin the compositor running while it has no clients.
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeSetCompositorHold(
    _env: JNIEnv,
    _class: JClass,
    hold: jboolean,
) {
    let _phase = LIFECYCLE.phase.lock().unwrap();
    DEBUG_HOLD.store(hold != 0, Ordering::SeqCst);
}

/// True while a compositor thread exists (including one tearing down).
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeIsCompositorRunning(
    _env: JNIEnv,
    _class: JClass,
) -> jboolean {
    (*LIFECYCLE.phase.lock().unwrap() == Phase::Running) as jboolean
}

/// Reconcile the per-distro ando broker listeners to exactly the
/// enabled set (see ando.rs / notes/ando.md). `ids[i]` is an install id
/// and `paths[i]` its host-side socket path
/// (`<appData>/distros/<id>/ando/ando.sock`); the two arrays are
/// parallel. Called from `AndoBrokers.refresh` at startup and on every
/// ando install/uninstall/toggle. Idempotent.
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeSyncAndoBrokers(
    mut env: JNIEnv,
    _class: JClass,
    ids: JObjectArray,
    paths: JObjectArray,
) {
    init_native_logging();
    let ids = match jstring_array(&mut env, &ids) {
        Ok(v) => v,
        Err(e) => {
            log::error!("nativeSyncAndoBrokers: bad ids array: {}", e);
            return;
        }
    };
    let paths = match jstring_array(&mut env, &paths) {
        Ok(v) => v,
        Err(e) => {
            log::error!("nativeSyncAndoBrokers: bad paths array: {}", e);
            return;
        }
    };
    if ids.len() != paths.len() {
        log::error!("nativeSyncAndoBrokers: length mismatch {} != {}", ids.len(), paths.len());
        return;
    }
    ando::sync(ids, paths);
}

/// Read a Java `String[]` into a `Vec<String>`.
fn jstring_array(env: &mut JNIEnv, arr: &JObjectArray) -> Result<Vec<String>, jni::errors::Error> {
    let len = env.get_array_length(arr)?;
    let mut out = Vec::with_capacity(len as usize);
    for i in 0..len {
        let obj = env.get_object_array_element(arr, i)?;
        let s: String = env.get_string(&JString::from(obj))?.into();
        out.push(s);
    }
    Ok(out)
}

/// Stop the compositor thread and wait until it is fully gone. The thread
/// reports back through `onCompositorStopped`; its teardown never waits on
/// the caller's thread.
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeStopCompositor(
    _env: JNIEnv,
    _class: JClass,
) {
    info!("nativeStopCompositor");
    let phase = LIFECYCLE.phase.lock().unwrap();
    RUNNING.store(false, Ordering::SeqCst);
    event_loop::wake();
    if !wait_for_idle(phase).1 {
        log::error!("nativeStopCompositor: compositor thread did not exit");
    }
}

// ---------------------------------------------------------------------------
// JNI: per-Activity surface lifecycle (CompositorActivity)
// ---------------------------------------------------------------------------

fn jstring_to_id(env: &mut JNIEnv, s: JString) -> ActivityId {
    env.get_string(&s).map(|s| s.into()).unwrap_or_else(|_| "primary".to_string())
}

// JNI ABI requires non-unsafe `extern "system" fn`. The Surface jobject is
// already validated by Android before it reaches this entry point.
#[allow(clippy::not_unsafe_ptr_arg_deref)]
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeRegisterActivitySurface(
    mut env: JNIEnv,
    _class: JClass,
    activity_id: JString,
    surface: jobject,
    width: i32,
    height: i32,
) {
    cache_jni_globals(&mut env);
    let activity_id = jstring_to_id(&mut env, activity_id);

    let window_ptr = unsafe {
        let ptr = ndk_sys::ANativeWindow_fromSurface(env.get_raw(), surface);
        if ptr.is_null() {
            log::error!("Failed to get ANativeWindow from Surface for {}", activity_id);
            return;
        }
        ptr as *mut c_void
    };

    let w = if width > 0 { width } else { unsafe { ndk_sys::ANativeWindow_getWidth(window_ptr as *mut _) } };
    let h = if height > 0 { height } else { unsafe { ndk_sys::ANativeWindow_getHeight(window_ptr as *mut _) } };
    info!("nativeRegisterActivitySurface({}): {}x{}", activity_id, w, h);

    host::send_surface_event(SurfaceEvent::Register {
        activity_id,
        native_window: window_ptr as usize,
        width: w,
        height: h,
    });
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeOnActivitySurfaceChanged(
    mut env: JNIEnv,
    _class: JClass,
    activity_id: JString,
    width: i32,
    height: i32,
) {
    let activity_id = jstring_to_id(&mut env, activity_id);
    info!("nativeOnActivitySurfaceChanged({}): {}x{}", activity_id, width, height);
    host::send_surface_event(SurfaceEvent::SurfaceChanged { activity_id, width, height });
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeOnActivitySurfaceDestroyed(
    mut env: JNIEnv,
    _class: JClass,
    activity_id: JString,
) {
    let activity_id = jstring_to_id(&mut env, activity_id);
    info!("nativeOnActivitySurfaceDestroyed({})", activity_id);
    host::send_surface_event(SurfaceEvent::SurfaceDestroyed { activity_id });
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeOnActivityDestroyed(
    mut env: JNIEnv,
    _class: JClass,
    activity_id: JString,
) {
    let activity_id = jstring_to_id(&mut env, activity_id);
    info!("nativeOnActivityDestroyed({})", activity_id);
    host::send_surface_event(SurfaceEvent::ActivityDestroyed { activity_id });
}

// ---------------------------------------------------------------------------
// JNI: launch splash (launch.rs)
// ---------------------------------------------------------------------------

/// Reserve the splash Activity `launch_id` as the host for a launch's
/// first window. Returns the activation token to hand the program, or
/// null if no compositor answered. Blocks until the event loop has it.
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeReserveLaunchHost(
    mut env: JNIEnv,
    _class: JClass,
    launch_id: JString,
    desktop_id: JString,
    pointer_emulation: jint,
) -> jobject {
    let launch_id = jstring_to_id(&mut env, launch_id);
    let desktop_id: String = env.get_string(&desktop_id).map(|s| s.into()).unwrap_or_default();
    // Negative: no override.
    let pointer_emulation = pointer_emulation::Mode::from_index(pointer_emulation);
    let (tx, rx) = mpsc::channel();
    if !host::send_surface_event(SurfaceEvent::ReserveLaunch {
        launch_id,
        desktop_id,
        pointer_emulation,
        response: tx,
    }) {
        return std::ptr::null_mut();
    }
    // The event loop may still be setting up after a cold start.
    let Ok(token) = rx.recv_timeout(Duration::from_secs(5)) else {
        return std::ptr::null_mut();
    };
    match env.new_string(token) {
        Ok(s) => s.into_raw(),
        Err(_) => std::ptr::null_mut(),
    }
}

/// The launched program's session id (`sid` <= 0: unknown), or that it
/// exited.
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeUpdateLaunch(
    mut env: JNIEnv,
    _class: JClass,
    launch_id: JString,
    sid: jint,
    exited: jboolean,
) {
    let launch_id = jstring_to_id(&mut env, launch_id);
    let sid = (sid > 0).then_some(sid);
    host::send_surface_event(SurfaceEvent::UpdateLaunch { launch_id, sid, exited: exited != 0 });
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeReleaseLaunchHost(
    mut env: JNIEnv,
    _class: JClass,
    launch_id: JString,
) {
    let launch_id = jstring_to_id(&mut env, launch_id);
    host::send_surface_event(SurfaceEvent::ReleaseLaunch { launch_id });
}

// ---------------------------------------------------------------------------
// JNI: input (touch). Per-Activity tagging arrives in phase 6.
// ---------------------------------------------------------------------------

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeOnTouchEvent(
    mut env: JNIEnv,
    _class: JClass,
    activity_id: JString,
    action: i32,
    pointer_id: i32,
    x: f32,
    y: f32,
    event_time: i64,
) {
    // Android MotionEvent actions
    const ACTION_DOWN: i32 = 0;
    const ACTION_UP: i32 = 1;
    const ACTION_MOVE: i32 = 2;
    const ACTION_POINTER_DOWN: i32 = 5;
    const ACTION_POINTER_UP: i32 = 6;

    let activity_id = jstring_to_id(&mut env, activity_id);
    let time = event_time as u32;
    let event = match action {
        ACTION_DOWN | ACTION_POINTER_DOWN => input::TouchEvent::Down { id: pointer_id, x, y, time, activity_id },
        ACTION_MOVE => input::TouchEvent::Motion { id: pointer_id, x, y, time },
        ACTION_UP | ACTION_POINTER_UP => input::TouchEvent::Up { id: pointer_id, time },
        _ => return,
    };
    input::send_touch_event(event);
}

/// Pointer (real mouse) events from `CompositorActivity`. Android-specific
/// constants and unit conversion live here so Kotlin only has to classify
/// and forward; see notes/input.md ("Pointer Input").
///
/// `kind`: 0 = motion, 1 = button, 2 = axis.
/// `button` is an Android `MotionEvent.BUTTON_*` bit; `vscroll`/`hscroll`
/// are raw `AXIS_VSCROLL`/`AXIS_HSCROLL` values in wheel detents.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeOnPointerEvent(
    mut env: JNIEnv,
    _class: JClass,
    activity_id: JString,
    kind: i32,
    x: f32,
    y: f32,
    button: i32,
    pressed: bool,
    vscroll: f32,
    hscroll: f32,
    from_touchpad: bool,
    stop: bool,
    event_time: i64,
) {
    const KIND_MOTION: i32 = 0;
    const KIND_BUTTON: i32 = 1;
    const KIND_AXIS: i32 = 2;

    // Android MotionEvent.BUTTON_* -> linux/input-event-codes.h BTN_*.
    const BUTTON_PRIMARY: i32 = 1 << 0;
    const BUTTON_SECONDARY: i32 = 1 << 1;
    const BUTTON_TERTIARY: i32 = 1 << 2;
    const BUTTON_BACK: i32 = 1 << 3;
    const BUTTON_FORWARD: i32 = 1 << 4;

    // One wheel detent is AXIS_VSCROLL == 1.0, and one detent is 120 in
    // wl_pointer.axis_value120. The legacy `axis` value is in logical
    // pixels; 15 per detent matches libinput's wheel-click angle, which is
    // what desktop clients are tuned against. Deliberately not
    // ViewConfiguration.getScaledVerticalScrollFactor(), which is in
    // density-scaled physical pixels and would make scroll distance depend
    // on the phone.
    const LOGICAL_PX_PER_DETENT: f64 = 15.0;

    let activity_id = jstring_to_id(&mut env, activity_id);
    let time = event_time as u32;
    let event = match kind {
        KIND_MOTION => input::PointerEvent::Motion { x, y, time, activity_id },
        KIND_BUTTON => {
            let code = match button {
                BUTTON_PRIMARY => 0x110,   // BTN_LEFT
                BUTTON_SECONDARY => 0x111, // BTN_RIGHT
                BUTTON_TERTIARY => 0x112,  // BTN_MIDDLE
                BUTTON_BACK => 0x113,      // BTN_SIDE
                BUTTON_FORWARD => 0x114,   // BTN_EXTRA
                _ => return,
            };
            input::PointerEvent::Button { code, pressed, time, activity_id }
        }
        KIND_AXIS => {
            // Android AXIS_VSCROLL is positive scrolling away from the user;
            // Wayland's vertical axis is positive downward. Negate vertical
            // only — AXIS_HSCROLL is already positive-right. No "natural
            // scrolling" inversion here; that is the client's business.
            let v = vscroll as f64;
            let h = hscroll as f64;
            input::PointerEvent::Axis {
                dx: h * LOGICAL_PX_PER_DETENT,
                dy: -v * LOGICAL_PX_PER_DETENT,
                v120_x: (h * 120.0).round() as i32,
                v120_y: (-v * 120.0).round() as i32,
                source: if from_touchpad {
                    input::PointerAxisSource::Finger
                } else {
                    input::PointerAxisSource::Wheel
                },
                stop,
                time,
                activity_id,
            }
        }
        _ => return,
    };
    input::send_pointer_event(event);
}

/// Android told us whether any mouse-class `InputDevice` is attached. Drives
/// one of the two reasons the seat advertises `wl_pointer` — see
/// `compositor::PointerCapability`.
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeOnMouseAttachedChanged(
    _env: JNIEnv,
    _class: JClass,
    attached: bool,
) {
    info!("nativeOnMouseAttachedChanged({})", attached);
    host::send_surface_event(SurfaceEvent::MouseAttachedChanged { attached });
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeOnActivityFocusChanged(
    mut env: JNIEnv,
    _class: JClass,
    activity_id: JString,
    has_focus: bool,
) {
    let activity_id = jstring_to_id(&mut env, activity_id);
    info!("nativeOnActivityFocusChanged({}, {})", activity_id, has_focus);
    host::send_surface_event(SurfaceEvent::FocusChanged { activity_id, has_focus });
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeOnActivityFullscreenChanged(
    mut env: JNIEnv,
    _class: JClass,
    activity_id: JString,
    fullscreen: bool,
) {
    let activity_id = jstring_to_id(&mut env, activity_id);
    info!("nativeOnActivityFullscreenChanged({}, {})", activity_id, fullscreen);
    host::send_surface_event(SurfaceEvent::FullscreenChanged { activity_id, fullscreen });
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeOnBackPressed(
    mut env: JNIEnv,
    _class: JClass,
    activity_id: JString,
) {
    let activity_id = jstring_to_id(&mut env, activity_id);
    host::send_surface_event(SurfaceEvent::BackPressed { activity_id });
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeOnHardwareKeyEvent(
    mut env: JNIEnv,
    _class: JClass,
    activity_id: JString,
    keycode: i32,
    pressed: bool,
    repeat_count: i32,
) -> jboolean {
    let activity_id = jstring_to_id(&mut env, activity_id);
    let Some(evdev_keycode) = keymap::android_to_evdev(keycode) else { return 0 };

    host::send_surface_event(SurfaceEvent::HardwareKey {
        activity_id,
        evdev_keycode,
        pressed,
        repeat_count: repeat_count.max(0) as u32,
    });
    1
}

// ---------------------------------------------------------------------------
// JNI: Text input events from Android InputConnection
// ---------------------------------------------------------------------------

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeCommitText(
    mut env: JNIEnv,
    _class: JClass,
    text: jni::objects::JString,
    delete_before: jint,
    delete_after: jint,
) {
    let text: String = env.get_string(&text).map(|s| s.into()).unwrap_or_default();
    // Gboard sends Enter as commitText("\n") — route as a real key event
    if text == "\n" {
        text_input::send_text_input_event(text_input::TextInputEvent::KeyPress { keycode: keymap::EVDEV_KEY_ENTER });
    } else {
        text_input::send_text_input_event(text_input::TextInputEvent::CommitString {
            text,
            delete_before: delete_before.max(0) as u32,
            delete_after: delete_after.max(0) as u32,
        });
    }
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeSetComposingText(
    mut env: JNIEnv,
    _class: JClass,
    text: jni::objects::JString,
    delete_before: jint,
    delete_after: jint,
) {
    let text: String = env.get_string(&text).map(|s| s.into()).unwrap_or_default();
    text_input::send_text_input_event(text_input::TextInputEvent::SetPreeditString {
        text,
        delete_before: delete_before.max(0) as u32,
        delete_after: delete_after.max(0) as u32,
    });
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeFinishComposingText(
    _env: JNIEnv,
    _class: JClass,
) {
    text_input::send_text_input_event(text_input::TextInputEvent::FinishComposingText);
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeSendKeyEvent(
    _env: JNIEnv,
    _class: JClass,
    keycode: i32,
) {
    if let Some(evdev) = keymap::android_to_evdev(keycode) {
        text_input::send_text_input_event(
            text_input::TextInputEvent::KeyPress { keycode: evdev },
        );
    }
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeSendKeyState(
    _env: JNIEnv,
    _class: JClass,
    keycode: i32,
    pressed: bool,
) {
    if let Some(evdev) = keymap::android_to_evdev(keycode) {
        text_input::send_text_input_event(
            text_input::TextInputEvent::KeyState {
                keycode: evdev,
                pressed,
            },
        );
    }
}

// ---------------------------------------------------------------------------
// JNI: State query from Android
// ---------------------------------------------------------------------------

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeQueryState(
    env: JNIEnv,
    _class: JClass,
) -> jobject {
    let Some(sender) = STATE_QUERY_SENDER.lock().unwrap().as_ref().cloned() else {
        return std::ptr::null_mut();
    };
    let (tx, rx) = mpsc::channel();
    if sender.send(tx).is_err() {
        return std::ptr::null_mut();
    }
    let payload = match rx.recv_timeout(Duration::from_secs(1)) {
        Ok(payload) => payload,
        Err(_) => return std::ptr::null_mut(),
    };
    match env.new_string(payload) {
        Ok(s) => s.into_raw(),
        Err(e) => {
            log::error!("nativeQueryState: new_string failed: {}", e);
            std::ptr::null_mut()
        }
    }
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeSetTintBuffersByType(
    _env: JNIEnv,
    _class: JClass,
    enabled: jboolean,
) {
    render::TINT_BUFFERS_BY_TYPE.store(enabled != 0, Ordering::Relaxed);
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeSetOutputScale(
    _env: JNIEnv,
    _class: JClass,
    scale: f32,
) {
    match sanitize_output_scale(scale as f64) {
        Some(scale) => {
            host::send_surface_event(SurfaceEvent::OutputScaleChanged { scale });
        }
        None => log::error!("Ignoring invalid output scale: {}", scale),
    }
}

/// Refresh rate (mHz) the Activity's display runs at for this app.
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeSetOutputRefreshRate(
    _env: JNIEnv,
    _class: JClass,
    mhz: jint,
) {
    if mhz <= 0 {
        log::error!("Ignoring invalid output refresh rate: {}", mhz);
        return;
    }
    host::send_surface_event(SurfaceEvent::OutputRefreshChanged { mhz: mhz as u32 });
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeSetXwaylandEnabled(
    _env: JNIEnv,
    _class: JClass,
    enabled: jboolean,
) {
    activation::set_x11_enabled(enabled != 0);
    host::send_surface_event(SurfaceEvent::XwaylandChanged {
        enabled: enabled != 0,
    });
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeSetPointerEmulation(
    _env: JNIEnv,
    _class: JClass,
    mode: jint,
) {
    if let Some(mode) = pointer_emulation::Mode::from_index(mode) {
        host::send_surface_event(SurfaceEvent::PointerEmulationChanged { mode });
    }
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeCloseAllClientsForTest(
    _env: JNIEnv,
    _class: JClass,
) -> jint {
    let (tx, rx) = mpsc::channel();
    if !host::send_surface_event(SurfaceEvent::CloseAllClientsForTest { response: tx }) {
        return -1;
    }
    match rx.recv_timeout(Duration::from_secs(1)) {
        Ok(closed) => closed.try_into().unwrap_or(jint::MAX),
        Err(_) => -1,
    }
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeOnAndroidClipAvailable(
    _env: JNIEnv,
    _class: JClass,
    timestamp_ms: jlong,
    own_write: jboolean,
) {
    clipboard::send_android_clip_available(timestamp_ms, own_write != 0);
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeClipboardDebugState(
    env: JNIEnv,
    _class: JClass,
) -> jobject {
    match env.new_string(clipboard::debug_state()) {
        Ok(s) => s.into_raw(),
        Err(e) => {
            log::error!("nativeClipboardDebugState: new_string failed: {}", e);
            std::ptr::null_mut()
        }
    }
}

// ---------------------------------------------------------------------------
// JNI: Launcher (LauncherActivity)
// ---------------------------------------------------------------------------

/// Scan a rootfs for installed `.desktop` apps and return the result as a
/// JSON-encoded string. The launcher activity parses this on the Kotlin
/// side; keeping the wire format string-shaped means we don't have to
/// declare or look up Java classes from Rust.
///
/// JSON shape: array of `{id, name, comment, exec, terminal}`. Empty
/// array on any error / missing rootfs (the caller treats that as "no
/// apps").
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeLauncherScan(
    mut env: JNIEnv,
    _class: JClass,
    rootfs: JString,
) -> jobject {
    let rootfs: String = match env.get_string(&rootfs) {
        Ok(s) => s.into(),
        Err(e) => {
            log::error!("nativeLauncherScan: bad rootfs string: {}", e);
            return std::ptr::null_mut();
        }
    };
    let json = launcher::scan_json(std::path::Path::new(&rootfs));
    match env.new_string(json) {
        Ok(s) => s.into_raw(),
        Err(e) => {
            log::error!("nativeLauncherScan: new_string failed: {}", e);
            std::ptr::null_mut()
        }
    }
}

/// Resolve one `Icon=` value against a rootfs, as the launcher scan
/// would: a PNG path, or empty. Pure file I/O; call off the UI thread.
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeResolveIcon(
    mut env: JNIEnv,
    _class: JClass,
    rootfs: JString,
    value: JString,
) -> jobject {
    let (rootfs, value): (String, String) = match (env.get_string(&rootfs), env.get_string(&value)) {
        (Ok(r), Ok(v)) => (r.into(), v.into()),
        _ => {
            log::error!("nativeResolveIcon: bad string argument");
            return std::ptr::null_mut();
        }
    };
    let path = launcher::resolve_icon(std::path::Path::new(&rootfs), &value);
    match env.new_string(path) {
        Ok(s) => s.into_raw(),
        Err(e) => {
            log::error!("nativeResolveIcon: new_string failed: {}", e);
            std::ptr::null_mut()
        }
    }
}

/// Every icon name in a rootfs as a JSON array of `{name, user}`
/// (`launcher::list_icons_json`). Pure file I/O; call off the UI thread.
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeListIcons(
    mut env: JNIEnv,
    _class: JClass,
    rootfs: JString,
) -> jobject {
    let rootfs: String = match env.get_string(&rootfs) {
        Ok(s) => s.into(),
        Err(e) => {
            log::error!("nativeListIcons: bad rootfs string: {}", e);
            return std::ptr::null_mut();
        }
    };
    let json = launcher::list_icons_json(std::path::Path::new(&rootfs));
    match env.new_string(json) {
        Ok(s) => s.into_raw(),
        Err(e) => {
            log::error!("nativeListIcons: new_string failed: {}", e);
            std::ptr::null_mut()
        }
    }
}

/// Rasterize an SVG file to a `px`² PNG (`icon_cache::rasterize_file`),
/// for icons imported into the launcher store. File I/O and a render;
/// call off the UI thread.
#[unsafe(no_mangle)]
pub extern "system" fn Java_me_phie_tawc_compositor_NativeBridge_nativeRasterizeIcon(
    mut env: JNIEnv,
    _class: JClass,
    src: JString,
    dst: JString,
    px: jint,
) -> jboolean {
    let (src, dst): (String, String) = match (env.get_string(&src), env.get_string(&dst)) {
        (Ok(s), Ok(d)) => (s.into(), d.into()),
        _ => {
            log::error!("nativeRasterizeIcon: bad string argument");
            return 0;
        }
    };
    let ok = px > 0
        && icon_cache::rasterize_file(std::path::Path::new(&src), std::path::Path::new(&dst), px as u32);
    jboolean::from(ok)
}

// ---------------------------------------------------------------------------
// Reverse JNI: Compositor → Android
// ---------------------------------------------------------------------------

/// Call a static void method on NativeBridge from any thread.
/// Attaches to the JVM if needed.
pub fn call_native_bridge_void(method: &str, sig: &str, args: &[JValue]) {
    with_native_bridge(method, |env, class| {
        env.call_static_method(class, method, sig, args)?;
        Ok(())
    });
}

fn with_native_bridge(
    context: &str,
    f: impl FnOnce(&mut JNIEnv, JClass) -> jni::errors::Result<()>,
) {
    with_native_bridge_result(context, f);
}

/// Like [`with_native_bridge`], but propagates the callback's value.
/// `None` means the JVM plumbing or the callback itself failed.
fn with_native_bridge_result<T>(
    context: &str,
    f: impl FnOnce(&mut JNIEnv, JClass) -> jni::errors::Result<T>,
) -> Option<T> {
    let vm = match JAVA_VM.get() {
        Some(vm) => vm,
        None => { log::error!("JavaVM not cached for {}", context); return None; }
    };
    let class_ref = match NATIVE_BRIDGE_CLASS.get() {
        Some(r) => r,
        None => { log::error!("NativeBridge class not cached for {}", context); return None; }
    };
    let mut env = match vm.attach_current_thread() {
        Ok(env) => env,
        Err(e) => { log::error!("attach_current_thread failed for {}: {}", context, e); return None; }
    };

    let local_class = match env.new_local_ref(class_ref.as_obj()) {
        Ok(class) => class,
        Err(e) => {
            log::error!("new_local_ref(NativeBridge) failed for {}: {}", context, e);
            return None;
        }
    };
    let class = unsafe { JClass::from_raw(local_class.as_raw()) };
    match f(&mut env, class) {
        Ok(value) => Some(value),
        Err(e) => {
            log::error!("Reverse JNI {} failed: {}", context, e);
            // A Java exception left pending kills the process when the
            // thread detaches; log and clear it here so no callee has to.
            if env.exception_check().unwrap_or(false) {
                let _ = env.exception_describe();
                let _ = env.exception_clear();
            }
            None
        }
    }
}

/// Reverse-JNI: push the Wayland client's authoritative surrounding text +
/// selection up to Android, replacing the TawcInputConnection attached to
/// `activity_id`. Called from the calloop thread whenever the focused client
/// commits a `set_surrounding_text`. `sel_start`/`sel_end` are UTF-16
/// code-unit offsets within `text` (Android's native editor measure).
pub fn update_editable_text(activity_id: &str, text: &str, sel_start: i32, sel_end: i32, authoritative: bool) {
    with_native_bridge("onUpdateEditableText", |env, class| {
        let activity_jstr = env.new_string(activity_id)?;
        let text_jstr = env.new_string(text)?;
        env.call_static_method(
            class,
            "onUpdateEditableText",
            "(Ljava/lang/String;Ljava/lang/String;IIZ)V",
            &[
                (&activity_jstr).into(),
                (&text_jstr).into(),
                JValue::Int(sel_start),
                JValue::Int(sel_end),
                JValue::Bool(authoritative as u8),
            ],
        )?;
        Ok(())
    });
}

/// Reverse-JNI: show the Android soft keyboard for one compositor Activity.
pub fn show_keyboard_from_native(activity_id: &str) {
    with_native_bridge("onShowKeyboard", |env, class| {
        let activity_jstr = env.new_string(activity_id)?;
        env.call_static_method(
            class,
            "onShowKeyboard",
            "(Ljava/lang/String;)V",
            &[(&activity_jstr).into()],
        )?;
        Ok(())
    });
}

/// Reverse-JNI: hide the Android soft keyboard for one compositor Activity.
pub fn hide_keyboard_from_native(activity_id: &str) {
    with_native_bridge("onHideKeyboard", |env, class| {
        let activity_jstr = env.new_string(activity_id)?;
        env.call_static_method(
            class,
            "onHideKeyboard",
            "(Ljava/lang/String;)V",
            &[(&activity_jstr).into()],
        )?;
        Ok(())
    });
}

/// Reverse-JNI: update the EditorInfo cached for one compositor Activity and
/// restart that Activity's input connection if it is live.
pub fn update_ime_content_type_from_native(activity_id: &str, input_type: i32, ime_flags: i32) {
    with_native_bridge("onContentTypeChanged", |env, class| {
        let activity_jstr = env.new_string(activity_id)?;
        env.call_static_method(
            class,
            "onContentTypeChanged",
            "(Ljava/lang/String;II)V",
            &[
                (&activity_jstr).into(),
                JValue::Int(input_type),
                JValue::Int(ime_flags),
            ],
        )?;
        Ok(())
    });
}

/// Reverse-JNI: the real Android clipboard read backing a paste of the
/// compositor-owned Android selection. Runs on a clipboard-fetch thread,
/// never the event loop (ClipboardManager is a binder proxy, safe off the
/// main thread). `None` means no readable text clip: read denied (TAWC
/// not focused), non-text clip, or over the size cap.
pub fn fetch_android_clipboard_text() -> Option<String> {
    with_native_bridge_result("fetchClipboardText", |env, class| {
        let result = env
            .call_static_method(class, "fetchClipboardText", "()Ljava/lang/String;", &[])?
            .l()?;
        if result.is_null() {
            return Ok(None);
        }
        let jstr = JString::from(result);
        let text: String = env.get_string(&jstr)?.into();
        Ok(Some(text))
    })
    .flatten()
}

/// Reverse-JNI: `tty_nr` of the terminal tab the user is looking at, 0
/// for none (see [`clipboard::allow_data_control_read`]).
pub fn focused_terminal_tty() -> i32 {
    with_native_bridge_result("focusedTerminalTty", |env, class| {
        env.call_static_method(class, "focusedTerminalTty", "()I", &[])?.i()
    })
    .unwrap_or(0)
}

/// Reverse-JNI: push compositor/Wayland-owned text into Android's real
/// ClipboardManager. Kotlin's announce path tags the write with TAWC's
/// own clip label so the resulting clipboard-changed announce doesn't
/// replace the live Wayland owner with our own mirror.
pub fn set_android_clipboard_text(text: &str) {
    with_native_bridge("onSetAndroidClipboardText", |env, class| {
        let text_jstr = env.new_string(text)?;
        env.call_static_method(
            class,
            "onSetAndroidClipboardText",
            "(Ljava/lang/String;)V",
            &[(&text_jstr).into()],
        )?;
        Ok(())
    });
}

/// Reverse-JNI: ask Kotlin to start a new `CompositorActivity` for the
/// given activity_id. The Activity will eventually call back via
/// `nativeRegisterActivitySurface` once its `SurfaceView` is laid out.
///
/// Phase 3 wires this up; phase 5 starts using it (single_activity_mode
/// is true through phase 4 so this path isn't taken yet).
pub fn spawn_activity_from_native(activity_id: &str) {
    with_native_bridge("spawnActivity", |env, class| {
        let id_jstr = env.new_string(activity_id)?;
        env.call_static_method(
            class,
            "spawnActivity",
            "(Ljava/lang/String;)V",
            &[(&id_jstr).into()],
        )?;
        Ok(())
    });
}

/// Reverse-JNI: a root window was assigned to the reserved launch host.
pub fn launch_matched_from_native(launch_id: &str) {
    call_native_bridge_string("onLaunchMatched", launch_id);
}

/// Reverse-JNI: the matched launch host rendered its window; the splash
/// can go.
pub fn launch_shown_from_native(launch_id: &str) {
    call_native_bridge_string("onLaunchShown", launch_id);
}

/// Reverse-JNI: bring an existing window's task to the front
/// (xdg-activation).
pub fn activate_activity_from_native(activity_id: &str) {
    call_native_bridge_string("activateActivity", activity_id);
}

/// Call a static `(String)V` method on NativeBridge.
fn call_native_bridge_string(method: &str, arg: &str) {
    with_native_bridge(method, |env, class| {
        let jstr = env.new_string(arg)?;
        env.call_static_method(class, method, "(Ljava/lang/String;)V", &[(&jstr).into()])?;
        Ok(())
    });
}

/// Reverse-JNI: ask Kotlin to finish (and remove from recents) the
/// `CompositorActivity` for the given activity_id.
pub fn finish_activity_from_native(activity_id: &str) {
    with_native_bridge("finishActivity", |env, class| {
        let id_jstr = env.new_string(activity_id)?;
        env.call_static_method(
            class,
            "finishActivity",
            "(Ljava/lang/String;)V",
            &[(&id_jstr).into()],
        )?;
        Ok(())
    });
}

/// Reverse-JNI: set the Android fullscreen/immersive-bars mode for one
/// compositor Activity.
pub fn set_activity_fullscreen_from_native(activity_id: &str, fullscreen: bool) {
    with_native_bridge("setActivityFullscreen", |env, class| {
        let id_jstr = env.new_string(activity_id)?;
        env.call_static_method(
            class,
            "setActivityFullscreen",
            "(Ljava/lang/String;Z)V",
            &[(&id_jstr).into(), JValue::Bool(if fullscreen { 1 } else { 0 })],
        )?;
        Ok(())
    });
}

/// Reverse-JNI: set the Android `PointerIcon` for one compositor Activity's
/// SurfaceView. `shape` is a CSS/`cursor-shape-v1` name (`default`, `text`,
/// `ew-resize`, …); the empty string means "hide the cursor". Kotlin owns the
/// name → `PointerIcon` constant mapping.
pub fn set_pointer_icon_from_native(activity_id: &str, shape: &str) {
    with_native_bridge("setPointerIcon", |env, class| {
        let id_jstr = env.new_string(activity_id)?;
        let shape_jstr = env.new_string(shape)?;
        env.call_static_method(
            class,
            "setPointerIcon",
            "(Ljava/lang/String;Ljava/lang/String;)V",
            &[(&id_jstr).into(), (&shape_jstr).into()],
        )?;
        Ok(())
    });
}

/// Reverse-JNI: set a client-drawn cursor bitmap as the Activity's
/// `PointerIcon`. `pixels` is packed `ARGB_8888`, row-major, `width * height`
/// entries, scaled by Kotlin to `dst_w x dst_h` physical pixels; the hotspot
/// is in those physical pixels. Used for legacy `wl_pointer.set_cursor`
/// surfaces (Xwayland, GTK3 custom cursors).
pub fn set_pointer_icon_bitmap_from_native(
    activity_id: &str,
    pixels: &[i32],
    width: i32,
    height: i32,
    dst_w: i32,
    dst_h: i32,
    hotspot_x: i32,
    hotspot_y: i32,
) {
    with_native_bridge("setPointerIconBitmap", |env, class| {
        let id_jstr = env.new_string(activity_id)?;
        let array = env.new_int_array(pixels.len() as i32)?;
        env.set_int_array_region(&array, 0, pixels)?;
        env.call_static_method(
            class,
            "setPointerIconBitmap",
            "(Ljava/lang/String;[IIIIIII)V",
            &[
                (&id_jstr).into(),
                (&array).into(),
                JValue::Int(width),
                JValue::Int(height),
                JValue::Int(dst_w),
                JValue::Int(dst_h),
                JValue::Int(hotspot_x),
                JValue::Int(hotspot_y),
            ],
        )?;
        Ok(())
    });
}

/// Reverse-JNI: update Android recents/task metadata for one compositor
/// Activity. Kotlin decodes the PNG path off the UI thread and falls
/// back to TAWC's app icon if no rootfs icon was found.
pub fn update_window_metadata_from_native(
    activity_id: &str,
    metadata: &compositor::WindowMetadata,
) {
    with_native_bridge("updateWindowMetadata", |env, class| {
        let id_jstr = env.new_string(activity_id)?;
        let title_jstr = env.new_string(&metadata.title)?;
        let app_id_jstr = env.new_string(&metadata.app_id)?;
        let desktop_id_jstr = env.new_string(&metadata.desktop_id)?;
        let desktop_name_jstr = env.new_string(&metadata.desktop_name)?;
        let icon_path_jstr = env.new_string(&metadata.icon_path)?;
        env.call_static_method(
            class,
            "updateWindowMetadata",
            "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
            &[
                (&id_jstr).into(),
                (&title_jstr).into(),
                (&app_id_jstr).into(),
                (&desktop_id_jstr).into(),
                (&desktop_name_jstr).into(),
                (&icon_path_jstr).into(),
            ],
        )?;
        Ok(())
    });
}

/// Reverse-JNI: publish the current compositor toplevel/window count for
/// the persistent Android notification.
pub fn update_toplevel_count_from_native(count: usize) {
    with_native_bridge("onToplevelCountChanged", |env, class| {
        env.call_static_method(
            class,
            "onToplevelCountChanged",
            "(I)V",
            &[JValue::Int(count as jint)],
        )?;
        Ok(())
    });
}

/// Default output scale used while no Activity has registered its size.
/// Fractional by default so the normal dev path exercises the fractional
/// scale protocol and rendering math.
const DEFAULT_OUTPUT_SCALE: f64 = 2.0;
const MIN_OUTPUT_SCALE: f64 = 0.5;
const MAX_OUTPUT_SCALE: f64 = 4.0;

fn sanitize_output_scale(scale: f64) -> Option<f64> {
    if !scale.is_finite() {
        return None;
    }
    Some(scale.clamp(MIN_OUTPUT_SCALE, MAX_OUTPUT_SCALE))
}

/// Start GL setup, then set up the Wayland display and socket. Then hand off
/// to the calloop event loop. The first `OutputHost` is added asynchronously
/// when an Activity calls `nativeRegisterActivitySurface`.
fn run_compositor(
    touch_channel: smithay::reexports::calloop::channel::Channel<input::TouchEvent>,
    pointer_channel: smithay::reexports::calloop::channel::Channel<input::PointerEvent>,
    text_input_channel: smithay::reexports::calloop::channel::Channel<text_input::TextInputEvent>,
    clipboard_channel: smithay::reexports::calloop::channel::Channel<clipboard::ClipboardEvent>,
    surface_event_channel: smithay::reexports::calloop::channel::Channel<SurfaceEvent>,
    state_query_channel: smithay::reexports::calloop::channel::Channel<StateQueryResponse>,
    external_channel: smithay::reexports::calloop::channel::Channel<OwnedFd>,
    initial_scale: f64,
    initial_physical_size: (i32, i32),
    initial_xwayland: bool,
    initial_pointer_emulation: pointer_emulation::Mode,
) -> Result<(), Box<dyn std::error::Error>> {
    // GL setup runs beside the Wayland setup below; see `LazyRenderState`.
    let render_state = LazyRenderState::spawn();

    // --- Wayland display + protocol state ---
    // The output is advertised from the start with the Android panel
    // metrics as a provisional mode. Real per-window geometry is still
    // unknown until the assigned Activity registers its SurfaceView, so
    // toplevel configures stay deferred until that size arrives — that
    // deferral, not a missing output, is what avoids configure(0,0) and
    // service-side window-size guesses.
    let mut wl_display: Display<TawcState> = Display::new()?;
    let scale = OutputScale::new(initial_scale);
    let output = smithay::output::Output::new(
        "tawc-0".to_string(),
        smithay::output::PhysicalProperties {
            size: (68, 150).into(),
            subpixel: smithay::output::Subpixel::Unknown,
            make: "tawc".into(),
            model: "Android".into(),
            serial_number: String::new(),
        },
    );

    let state = TawcState::new(
        &mut wl_display,
        scale,
        initial_physical_size,
        initial_xwayland,
        initial_pointer_emulation,
        render_state,
        output,
    );

    // --- Run ---
    event_loop::run(
        wl_display, state,
        touch_channel, pointer_channel, text_input_channel, clipboard_channel, state_query_channel,
        external_channel,
        surface_event_channel,
        &RUNNING,
    )
}
