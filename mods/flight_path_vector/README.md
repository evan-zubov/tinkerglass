# flight_path_vector

The classic HUD flight-path vector over DJI's picture: a circle with two wings and a tail,
placed where the aircraft is really going.

## Where the numbers come from

The goggles receive no aircraft telemetry from DJI on an O4 Air Unit flown by Betaflight or INAV;
the flight controller prints its readouts into the OSD canvas instead. This mod is preloaded into
`dji_glasses`, interposes `DisplayPortProcess` and reads three cells from that canvas:

| Readout | OSD element | Unit glyphs understood |
|---|---|---|
| GPS ground speed | the GPS speed element (the `0x70` speed label, or a km/h/mph unit) | km/h, mph, m/s, ft/s |
| Vertical speed / vario | the vario element (a `0x75`/`0x76` arrow, or an m/s/ft/s unit) | m/s, ft/s |
| Aircraft pitch | the pitch readout (`0x15`), the same one the pitch ladder uses | degrees |

Enable GPS speed, vertical speed and pitch in the flight controller's OSD layout. The speed and
vario values are kept across the FC's ~5 Hz canvas clear/repaint cycle for two seconds; with none
for longer than that the marker disappears (the mod's status page says *Waiting*).

## The projection

```
flight-path angle  γ = atan2(vertical speed, ground speed)
marker angle       β = γ − aircraft pitch − camera uptilt
screen offset      = tan(β) / tan(vertical FOV / 2)   of the half-height, up
```

That is a rectilinear lens on the 16:9 live view. The marker is **caged laterally**: the OSD
carries no ground course or sideslip, so only the vertical component can be computed and the
circle stays on the centreline. Roll does not move it — the camera and the picture roll with the
aircraft, and the velocity vector lies in the aircraft's vertical plane.

## Camera FOV presets

DJI publishes the **diagonal** FOV. The horizontal and vertical values below are derived for a
16:9 live view with a rectilinear lens (`tan²(d/2) = tan²(h/2) + tan²(v/2)`, `h/v = 16/9`):

| Preset | DJI diagonal | Horizontal | Vertical |
|---|---|---|---|
| O4 Air Unit | 117.6° | **110.4°** | **78.0°** |
| O4 Air Unit Pro | 155° | **151.5°** | **131.3°** |

The O4 Pro's 155° is its widest (Ultra Wide) mode; pick that mode in the camera so the preset
matches. The community measurement of the O4 Pro puts its horizontal FOV at about 151.45°, which
agrees. Only the vertical FOV moves the marker; the horizontal is kept in the preset for a future
uncaged (drift) version.

## Settings

- **Camera** — `O4` or `O4 Pro` (the table above).
- **Camera uptilt** — 0 = level, positive = camera tilted up, −30…60°.
- **Opacity** — 10…100 %.
- **Invert pitch** — if the marker moves the wrong way when the aircraft pitches.

The marker's colour follows the OSD Fonts `color` setting (its green, or DJI's white), like the
pitch ladder.

## Build and try it

```sh
./tg dev build --only=flight_path_vector --experimental
./tg dev push flight_path_vector --experimental
./tg install --experimental --mods=background,pcdisplay,sounds,pitch_ladder,osd_fonts,flight_path_vector --boot-start
```

At zero ground speed the flight-path angle is undefined, so the marker is hidden until the aircraft
is moving (about 1 m/s).
