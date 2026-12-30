# gpuprofile

Automatically choose which GPU drives the display session by starting X, or
a Wayland compositor, either on the integrated one (as normally) or the
discrete one.

## The problem

On most laptops with hybrid graphics the external video output is wired to
the discrete GPU. On the current state of NVIDIA drivers, when the
integrated GPU owns the session, on some setups *reverse PRIME* doesn't work
properly, leading to perceived lag on high resolution - high refresh rate
external monitors.

Handing the screen to the dGPU resolves this problem, however the GPU can't
reach lower power states, thus draining laptop batteries fast.

This utility fixes it by automatically starting the session on the
appropriate GPU based on the current state of the laptop (AC power, external
monitors).

## Why not optimus-manager

This utility is practically a dumbed down `optimus-manager`.

`gpuprofile` doesn't provide an integrated mode, nor all the different
switching modes. It is also lacks other features `optimus-manager` provides.
`gpuprofile` doesn't aim to be an optimus-manager successor. It aims to be
a simple daemon-less utility forcing the session on the gpu without changing
the graphics setup itself at all.


## Install

On Arch Linux it is in the AUR: `paru -S gpuprofile-git`. `cd arch && makepkg -fsi`
packages this folder instead, with your own changes.

Then enable the service as below. Anywhere else:

```bash
make
sudo make install
sudo systemctl daemon-reload
sudo systemctl enable gpuprofile.service
```

Bash and zsh completions are installed alongside the binary.

To run `once hybrid` and `once dgpu` without a password, e.g. from a status
bar menu, install the sudoers rule for a group, `wheel` by default:

```bash
sudo make install-sudoers                   # or SUDOGROUP=video, say
```

It is checked with `visudo` before it is installed, and covers only those two
commands; `make uninstall` removes it.

The package has the rule for `wheel` in `/usr/share/doc/gpuprofile/sudoers`; copy it with
`sudo install -m440 /usr/share/doc/gpuprofile/sudoers /etc/sudoers.d/gpuprofile`.

Upgrading from `xgpuprofile`: the options became commands (`--mode auto` is
now `mode auto`, `--restart-x` is `restart`), and every file was renamed.
Remove the old binary, service, config, man page, completions and
`/etc/X11/xorg.conf.d/10-xgpuprofile.conf`; X would otherwise read the old
fragment too.

## Modes

| mode | what it does |
|---|---|
| `hybrid` | keep the integrated GPU — the ordinary out of the box, low-power setup |
| `auto` | let the rule below decide |
| `dgpu` | always hand the session to the discrete GPU |

```bash
sudo gpuprofile mode auto     # saved, persists across reboots
sudo gpuprofile restart       # on X, apply now instead of at next login
```

## Rules

With `mode = auto`, `rule` decides when to use the discrete GPU:

| rule | uses the dGPU when |
|---|---|
| `both` | on mains **and** an external display attached (default) |
| `either` | on mains **or** an external display attached |
| `ac` | on mains, whatever is plugged in |
| `external` | an external display attached, whatever the power source |
| `always` | unconditionally — same as `mode = dgpu` |

An external display is one on an output of the discrete GPU: those are the
ones that lag. A display on an output of the integrated GPU does not count.

## One-off overrides

To use the discrete GPU — say, gaming with no monitor attached — without
touching your saved configuration:

```bash
sudo gpuprofile once dgpu
sudo gpuprofile restart       # on X; on Wayland, log out and back in
```

`once` writes nothing to `/etc/gpuprofile.conf`, so there's nothing to
undo: it lasts until the next `refresh` or reboot, and the one that runs at
boot decides again from your unchanged config. It applies to X and to
`drm-devices` alike. `once hybrid` works the same way in the other
direction.

## Checking state

```bash
gpuprofile                      # mode, what was detected, in sync or not
gpuprofile status --porcelain   # the same as key=value lines, for scripts
gpuprofile refresh --dry-run    # the decision, no root, changes nothing
```

`status` reports the running layout and the wanted layout separately, so a
mismatch is visible rather than silent — that's the case where the hardware
changed after you logged in. In a Wayland session the running GPU is the
first device the compositor was started with.

## Wayland

The same mode and rule work for Wayland compositors, which take the GPU
choice as a device list at startup instead of an Xorg fragment.
`drm-devices` prints it, the chosen GPU first, without root or writing
anything:

```sh
#!/bin/sh
# session launcher, e.g. the Exec= of your compositor's .desktop file
devs=$(gpuprofile drm-devices) && export WLR_DRM_DEVICES="$devs" AQ_DRM_DEVICES="$devs"
exec dwl
```

`WLR_DRM_DEVICES` is read by wlroots compositors (dwl, sway),
`AQ_DRM_DEVICES` by Hyprland. Both GPUs are always listed, so displays wired
to either keep working; only which one renders changes. The boot service is
not involved.

## Limitation

A decision is only made when the session starts. Plugging a display in
mid-session changes nothing until the next login (on X, after re-staging
with `refresh`), or reboot. `gpuprofile status` will tell you when you're in
that state.
