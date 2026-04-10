# sc-fprint

Direct fingerprint authentication for xfce4-screensaver using libfprint.
No fprintd, no polkit, no PAM module — just a Unix socket daemon and a
small screensaver patch.

## Components

### sc-fptest

Standalone CLI for enrolling and verifying fingerprints.

```
./sc-fptest info      # show device info and features
./sc-fptest enroll    # enroll right index finger → ~/.sc-fprint/finger.dat
./sc-fptest verify    # verify finger against saved print
```

### sc-fprintd

Daemon that keeps the fingerprint device open and serves verify requests
over a Unix socket at `$XDG_RUNTIME_DIR/sc-fprintd.sock`.

Protocol is text, newline-delimited:

| Direction | Message | Meaning |
|-----------|---------|---------|
| client → | `VERIFY\n` | Start fingerprint verification |
| client → | `CANCEL\n` | Abort current verification |
| → client | `READY\n` | Device ready, waiting for finger |
| → client | `MATCH\n` | Fingerprint matched |
| → client | `NO_MATCH\n` | Fingerprint did not match |
| → client | `ERROR:msg\n` | Error occurred |

One client at a time. Device stays open between requests.

### Protocol specification

The sc-fprintd protocol runs over a Unix stream socket. Messages are
UTF-8 text lines terminated by `\n` (0x0A). Each message is a single
line — no multi-line messages.

**Connection lifecycle:**

```
1. Client connects to $XDG_RUNTIME_DIR/sc-fprintd.sock
2. Client sends "VERIFY\n"
3. Server responds "READY\n" (device open, awaiting finger)
4. User places finger on sensor
5. Server responds with exactly one of:
   - "MATCH\n"       — enrolled print matched
   - "NO_MATCH\n"    — finger did not match enrolled print
   - "ERROR:msg\n"   — device or internal error (msg is free text)
6. Server closes the connection
```

**Cancellation:** Client may send `CANCEL\n` at any point after `VERIFY`
to abort a pending verification. The server cancels the in-flight
`fp_device_verify()` and responds with `ERROR:cancelled\n`.

**Busy rejection:** If a client connects while another is being served,
the server responds immediately with `ERROR:busy\n` and closes.

**Socket permissions:** `0600` — only the owning user can connect.
The socket path is determined by `$XDG_RUNTIME_DIR` (typically
`/run/user/$UID/`), falling back to `/tmp/sc-fprintd-$UID.sock`.

**Enrolled print location:** `~/.sc-fprint/finger.dat` — serialized
via `fp_print_serialize()`. Created by `sc-fptest enroll`.

### xfce4-screensaver patch

Minimal patch to `xfce4-screensaver-dialog.c` — adds a Unix socket client
that connects to sc-fprintd when the lock dialog appears. On `MATCH`, calls
the same unlock path as a successful password entry.

If the daemon is not running, the connection silently fails and password
entry works as usual.

## Building

Dependencies: `libfprint-2`, `glib-2.0` (both via pkg-config).

```
make              # builds sc-fptest and sc-fprintd
```

For the screensaver, rebuild xfce4-screensaver from its patched source:

```
cd /path/to/xfce4-screensaver
meson setup build
ninja -C build
```

## Setup

### 1. Enroll a fingerprint

```
./sc-fptest enroll
```

Follow the prompts — place and lift your finger for each stage.
The print is saved to `~/.sc-fprint/finger.dat`.

### 2. Start the daemon

```
./sc-fprintd
```

Needs access to the USB fingerprint device (root or a udev rule).
Runs in the foreground — use `&` or an init script.

### 3. Test with socat

```
socat READLINE UNIX-CONNECT:$XDG_RUNTIME_DIR/sc-fprintd.sock
```

Type `VERIFY`, press Enter, place your finger. You should see:

```
READY
MATCH
```

### 4. Lock screen test

With the patched xfce4-screensaver installed and sc-fprintd running,
lock the screen. Place your finger on the reader — it should unlock
without typing a password.

### 5. OpenRC init script

```
cp sc-fprintd.initd /etc/init.d/sc-fprintd
rc-update add sc-fprintd default
rc-service sc-fprintd start
```

Edit `/etc/conf.d/sc-fprintd` (optional) to override defaults:

```
SC_FPRINTD_USER=youruser
SC_FPRINTD_BINARY=/usr/local/bin/sc-fprintd
```

## Files

```
sc-fptest.c        CLI tool (enroll/verify/info)
sc-fprintd.c       Daemon (Unix socket + libfprint async)
sc-fprintd.initd   OpenRC init script
Makefile           Build rules
README.md          This file
```

Screensaver patch in:
```
../xfce4-screensaver/src/src/xfce4-screensaver-dialog.c
```

## Design notes

- The daemon uses libfprint's async GLib-integrated API (`fp_device_verify()`),
  so verification runs in the GLib main loop without blocking.
- The screensaver client uses `GIOChannel` to watch the socket fd in the
  GTK main loop — the callback fires even inside the nested `GMainLoop`
  that `gs_lock_plug_run()` creates while waiting for password input.
- Socket is `chmod 0600` — only the owning user can connect.
- SIGTERM triggers clean shutdown (close device, unlink socket).
