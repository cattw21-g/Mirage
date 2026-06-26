# Mirage

A macro bot for Geometry Dash, built with [Geode](https://geode-sdk.org).

Mirage records the buttons you press and plays them back. On top of a plain
replay it can run a saved macro out like a real grind: it learns the level over
many attempts, walls on the parts you mark hard, gets nervous near a new best,
and remembers how far it got between sessions.

## Features

- **Record & replay** – captures every input by gameplay step. A position track
  is recorded alongside the inputs and forced back on playback, so a replay
  follows the exact same path every attempt instead of drifting.
- **Practice recording** – record with practice mode on; checkpoints keep the run
  in one macro, and recording stops itself when you finish.
- **Macro browser** – save, load, rename and delete multiple macros. `.gdr2`
  files dropped in the macros folder load too.
- **StartPos sync** – one macro plays from the level start or any StartPos.
- **Human Grind** – an optional mode that plays a macro like a person grinding:
  a per-section learning curve, walls on hard parts, new-best nerves, tilt when
  stuck, warm-up and fatigue, human-paced retries, and six different ways to die.
  Progress is remembered per macro, with a bit of rust after a break.
- **Tools** – Noclip, Instant Respawn, No Death Effect.
- **Keybinds** – record / play / stop / open-menu, single key or `Ctrl` combo.

## Usage

Open the menu from the **Mirage button in the pause screen** (or the open-menu
keybind). Hit **Record**, play the level, then **Save**. Hit **Play** and enter
the level to watch it back. Turn on **Human Grind** in the Grind page to make a
saved macro play out like a real grind.

## Building

Requires the [Geode SDK](https://docs.geode-sdk.org/getting-started/) and a C++
toolchain.

```sh
geode build
```

The built `.geode` lands in `build/`.

## License

[MIT](LICENSE).
