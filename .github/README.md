# hyprlock, with my patches

This is [hyprlock](https://github.com/hyprwm/hyprlock), the lock screen of Hyprland, with changes I needed to use it on
[sway](https://github.com/nikarh/sway): as the lock screen and as the login screen. Everything about hyprlock itself is in
[its README](../README.md) and its [wiki](https://wiki.hypr.land/hypr-ecosystem/user/hyprlock/). Please don't report
problems with this fork there.

It's based on the latest hyprlock **release**, now 0.9.8.

![Locking and unlocking](https://raw.githubusercontent.com/nikarh/hyprlock/media/lock.webp)

| Feature | In short |
|---|---|
| [No black flash](#no-black-flash) | fades from the desktop and back |
| [Standby](#standby) | locks in about 30 ms |
| [Login screen](#login-screen) | a greetd greeter that looks like the lock screen |
| [Closed to other programs](#closed-to-other-programs) | passwords are wiped, its memory can't be read |
| [Fingerprint reader](#fingerprint-reader) | doesn't freeze the screen, works after sleep |

On Arch it's `hyprlock-nikarh-git` in [my pacman repository](https://github.com/nikarh/arch-repo).

## No black flash

**Why:** sway blanks the screen as soon as it's asked to lock, and hyprlock needed about 130 ms more for its first
frame.

Now that frame is ready before the lock is requested. With `fadeIn` and `fadeOut` it fades from the desktop and back;
the background used to be drawn at full opacity at once. This needs `wlr-layer-shell` and `wlr-screencopy`, without them
it locks like upstream does.

```
animations {
    enabled = true
    bezier = quick, 0.2, 0.8, 0.4, 1
    animation = fadeIn, 1, 2, quick
    animation = fadeOut, 1, 2, quick
}
```

**`compositor_fade`**, on [my sway](https://github.com/nikarh/sway#a-lock-screen-that-fades), fades over the live desktop
instead of a picture of it:

```
general {
    compositor_fade = true
}
```

hyprlock only changes its own opacity, with `wp_alpha_modifier_v1`, and sway keeps the desktop visible behind it until the
fade is over. So it takes no screenshot, and windows that sway hides from those look right in the fade. It's for the
lock screen, not for the login screen: that one fades from a picture of the boot splash. Other compositors may show
black behind it.

It also starts faster. It doesn't wait 100 ms for resources that are already loaded, loads text and images together, and
starts with the images before EGL. Plain shapes and scaled backgrounds need no framebuffer of the size of the screen.

**`--daemonize`** returns once the session is locked and the desktop is no longer visible, and keeps running in the
background. For locking before sleep:

```
exec swayidle -w before-sleep 'hyprlock --daemonize'
```

## Standby

**Why:** starting is most of the time it takes to lock, more so on a laptop with a slow CPU on battery.

`hyprlock --standby` loads everything and draws the first frame in advance, then waits. `hyprlock-client` asks it to
lock, which takes about 30 ms, and returns once the session is locked. Most of that is the wait for the compositor that
avoids the black flash, which `compositor_fade` doesn't need.

```
# sway's config
exec systemctl --user import-environment WAYLAND_DISPLAY && systemctl --user restart hyprlock-standby
exec swayidle -w before-sleep hyprlock-client
bindsym --locked $mod+Shift+Delete exec hyprlock-client
```

If there is no standby that answers, `hyprlock-client` starts hyprlock, with the arguments it was given. So it's always
safe to use instead of hyprlock.

It locks once and exits after the unlock, so nothing is left over from one lock to the next. The service then starts the
next one, also when the outputs, the config or an image in it change. While it waits it wakes up once a minute, for the
labels.

## Login screen

**Why:** I wanted the login screen to look exactly like the lock screen.

`hyprlock --greeter` is a [greetd](https://sr.ht/~kennylevinsen/greetd/) greeter. greetd checks the password and starts
the session, hyprlock only asks for it. It runs in a compositor of its own, for example sway with this config:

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

## Closed to other programs

**Why:** this is where the password is typed, and other programs of the same user could look.

- Typed passwords are wiped from memory once they are checked, deleted or cleared. Before, copies stayed behind until
  something else happened to overwrite them.
- Other programs can't read its memory, not even through a core dump of a crash they caused. The downside: there is no
  core dump to debug a crash with. To get one, remove the `PR_SET_DUMPABLE` calls.
- [My sway](https://github.com/nikarh/sway#only-one-lock-screen) can refuse every other lock screen. It recognizes this one
  by its AppArmor profile, which also keeps the code of others out of it. With such a profile (`Px`), `WAYLAND_DEBUG` does
  nothing: it would print the typed keys.

## Fingerprint reader

- It doesn't freeze the lock screen. Starting fprintd blocked it for about 400 ms, stopping a scan blocked it until the
  finger was lifted, also after a match.
- "Reading fingerprint" goes away when the finger is lifted without a result.
- It works after sleep, also when fprintd was restarted meanwhile.

And there's no crash when the session is already locked.

## How this fork is kept

There's a branch for each hyprlock release, `nikarh/0.9.8` now. It starts at upstream's tag, then come my commits. A new
release gets a new branch, and the old ones stay:

```sh
git fetch --tags upstream
git switch -c nikarh/0.9.9 nikarh/0.9.8
git rebase --onto v0.9.9 v0.9.8
```

To build it, follow [upstream's instructions](../README.md#building).
