# hyprlock
Hyprland's simple, yet multi-threaded and GPU-accelerated screen locking utility.

## This fork

[hyprlock](https://github.com/hyprwm/hyprlock) with changes I needed to use it on sway, as the lock screen and as the
login screen. `main` is upstream's `main` with my commits on top.

### Lock screen

- **No black flash when locking.** sway blanks the screen as soon as it is asked to lock, and hyprlock needed about
  130 ms more for its first frame. Now that frame is ready before the lock is requested.
- **Fades from the desktop and back.** The background was drawn at full opacity during `fadeIn` and `fadeOut`.
- **Locks faster.** It no longer waits 100 ms for resources that are already loaded, loads the text together with the
  images, and starts with the images before EGL. Plain shapes and scaled backgrounds are drawn without framebuffers of
  the size of the screen, which took longer to allocate than everything else on a laptop with a slow CPU on battery.
- **The fingerprint reader doesn't freeze it.** Starting fprintd blocked the lock screen for about 400 ms, stopping a
  scan blocked it until the finger was lifted, also after a match.
- **"Reading fingerprint" goes away** when the finger is lifted without a result.
- **The fingerprint reader works after sleep**, also when fprintd was restarted meanwhile. hyprlock didn't claim the
  reader again, so it had to be restarted too.
- **`--daemonize`** returns once the session is locked and the desktop is no longer visible, and keeps running in the
  background. For locking before sleep: `swayidle -w before-sleep 'hyprlock --daemonize'`.
- **No crash** when the session is already locked.

The first frame needs `wlr-layer-shell` and `wlr-screencopy`. Without them it locks like upstream does.

### Standby

Starting takes most of the time it takes to lock, more so on a laptop with a slow CPU on battery. `hyprlock --standby`
does it in advance: it loads everything and draws the first frame, then waits. `hyprlock-client` asks it to lock, which
takes about 30 ms, and returns once the session is locked, like `--daemonize`. Most of that is the wait for the
compositor that avoids the black flash.

If there is no standby that answers, `hyprlock-client` starts hyprlock, with the arguments it was given. So it is always
safe to use instead of hyprlock. For sway:

```
exec systemctl --user import-environment WAYLAND_DISPLAY && systemctl --user restart hyprlock-standby
exec swayidle -w before-sleep hyprlock-client
bindsym --locked $mod+Shift+Delete exec hyprlock-client
```

It locks once and exits after the unlock, so nothing is left over from one lock to the next. The service then starts the
next one, also when the outputs, the config or an image in it change. While it waits it wakes up once a minute, for the
labels.

### Login screen

`hyprlock --greeter` is a [greetd](https://sr.ht/~kennylevinsen/greetd/) greeter, so that the login screen can look
exactly like the lock screen. greetd checks the password and starts the session, hyprlock only asks for it. It runs in
a compositor of its own, for example sway with this in its config:

```
exec hyprlock --greeter -c /etc/greetd/hyprlock.conf
```

Up and Down switch the user, Left and Right the session (from `wayland-sessions`). The last choice is remembered.

| In the config | |
|---|---|
| `$USER`, `$DESC`, `$SESSION` | the user's name, full name and the session, for labels |
| `onclick = greeter:user`, `greeter:session` | switches to the next one |
| `greeter:exit_command` | ends the compositor after the login, `swaymsg exit` by default |
| `greeter:state_file` | where the last choice is kept, `/var/lib/hyprlock-greeter/state` by default |

It has no fingerprint login, no X11 sessions and no field for a user name that isn't in the list.

### Both

- **Typed passwords are wiped from memory** once they are checked, deleted or cleared. Before, copies stayed behind
  until something else happened to overwrite them.
- **Other programs can't read its memory**, not even through a core dump of a crash they caused. The downside: there is
  no core dump to debug a crash with. To get one, remove the `PR_SET_DUMPABLE` call in `src/main.cpp`.

### Syncing with upstream

The commits are rebased, not merged, so `main` is force-pushed:

```sh
git fetch upstream
git rebase upstream/main
git push --force-with-lease origin main
```

## Features
 - Uses the ext-session-lock protocol
 - Support for fractional-scale
 - Fully GPU accelerated
 - Multi-threaded resource acquisition
 - Blurred screenshot as the background
 - Native fingerprint support (using libfprint's dbus interface)
 - Some of Hyprland's eyecandy: gradient borders, blur, animations, shadows, etc.
 - and more...

## How it looks

![](https://i.ibb.co/8Bd98BP/20240220-00h12m46s.png)

## Docs / Configuration
[See the wiki](https://wiki.hypr.land/hypr-ecosystem/user/hyprlock/)

## Arch install

This fork, from [my pacman repository](https://github.com/nikarh/arch-repo):

```sh
pacman -S hyprlock-nikarh-git
```

Upstream's version is `hyprlock` in the official repositories.

## Building

### Deps
You need the following dependencies

- cairo
- hyprgraphics
- hyprlang
- hyprutils
- hyprwayland-scanner
- mesa (required is libgbm, libdrm and the opengl runtime)
- pam
- pango
- sdbus-cpp (>= 2.0.0)
- wayland-client
- wayland-protocols
- xkbcommon

Sometimes distro packages are missing required development files.
Such distros usually offer development versions of library package - commonly suffixed with `-devel` or `-dev`.

### Building

Building:
```sh
cmake --no-warn-unused-cli -DCMAKE_BUILD_TYPE:STRING=Release -S . -B ./build
cmake --build ./build --config Release --target hyprlock -j`nproc 2>/dev/null || getconf _NPROCESSORS_CONF`
```

Installation:
```sh
sudo cmake --install build
```
