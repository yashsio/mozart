<p align="center">
  <img src="https://raw.githubusercontent.com/yashsio/mozart/main/assets/mozart.png" alt="Mozart logo" height="300" width="500">
</p>

# Mozart - music player for the terminal and Wayland

A fast, minimal music player with two interfaces over the same libVLC
playback engine:

- **Native Wayland window** (default when `WAYLAND_DISPLAY` is set): a
  normal `xdg_toplevel` application (`app_id=mozart`) with cover art,
  a clickable/scrollable playlist, seek/volume drag bars, and a live
  appearance panel. Floating, tiling, size and workspace are entirely
  up to your compositor's window rules for `mozart`.
- **TUI** (`--tui`, or whenever Wayland is unavailable): the original
  fullscreen terminal UI.

There is one built-in theme. All settings — playback, UI preferences
and theme colours — live in the single file `~/.config/mozart/config`
(created on demand, `key=value` lines). Colour keys are optional and
take `#RRGGBB` values; anything absent falls back to the built-in
theme.

(one key per line). Window opacity is left to your compositor, e.g.
a window rule matching `app_id=mozart`. Your library and starred
tracks are state, kept separately in `~/.local/state/mozart/`.

Press `,` (or the **Style** button) in the Wayland UI to customize the
rest, applied instantly and saved to the same config file:

- 5 layouts (clean, sidebar, top, focus, compact — also auto-adapts to
  narrow windows)
- Corner radius (0 = sharp edges, the default), artwork pane and
  visualiser toggles
- Accessibility zoom 70%–250% (`Ctrl`+`+`/`-`/`0`, `Ctrl`+mousewheel, or
  the Style panel) scaling text, controls and spacing

Text is always rendered in a monospace font. Video files (mkv, mp4,
webm, …) can be added to the library too — their audio track is
played (marked with ▶ in the playlist); there is no video output.

On Linux, Mozart registers itself as `org.mpris.MediaPlayer2.mozart` on the
session bus, so it shows up in MPRIS-aware status bars (e.g. Waybar's `mpris`
module) and media control tools. On other platforms it builds without MPRIS.

    make MPRIS=1    # Linux build with MPRIS (default on Linux)
    make MPRIS=0    # universal build without MPRIS
    make WAYLAND=0  # build without the Wayland GUI (auto-detected)


![Mozart](./.github/assets/mozart.png)


## Dependencies

- libVLC
- FTXUI
- C++20 compiler
- sdbus-c++ 2.x (Linux only, for MPRIS support)
- wayland-client, wayland-protocols, cairo, pango, gdk-pixbuf, libxkbcommon
  (Wayland GUI only; auto-detected at build time)

## Installation

### NixOS

#### With NUR 
If you prefer Home Manager use the following:

    home.packages = with pkgs; [
        nur.repos.yashsio.mozart
    ];

If you don't use Home Manager use the following:

    environment.systemPackages = [
        nur.repos.yashsio.mozart
    ];

#### User level installation

Run the following command from the directory containing flake.nix

    nix profile install .#mozart

#### Build and run locally (for testing)

To build and run without installing:

    nix build
    ./result/bin/mozart

    or 

    nix run

Or with make (have to use "nix develop" command first):

    make && ./mozart

### Other Distributions

Just run the following command (if necessary as root) : 

    make clean install

## License
Licensed under [GPL-3.0](LICENSE)
