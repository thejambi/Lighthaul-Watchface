# Lighthaul Watchface

The [Lighthaul](https://github.com/thejambi) star map as a Pebble watchface.
Your ship flies itself: a fresh procedurally-generated map every day (shared
daily seed — every pilot flies the same galaxy), and every reachable port
carries a contract each bell window — the minute hand walks the whole board,
sweeping the gold route to a different destination every minute. At every
bell (hourly, or half-hourly) the ship performs the selected run — flight
cutscene, twin-paradox clocks and all — then refuels and shops the dock's
outfitter on its own. Offers are stateless: seeded from (map, day, window,
route), so missed bells replay identically and nothing needs persisting.

Each day is one complete career: start at dawn with $450 and a stock Courier,
end the day ranked. At midnight the day folds into your all-time records
(best day, most deliveries, highest gamma, streak) and a new map arrives.
There is no retirement — the pilot age cap from the game is gone; rank
progression over the day takes its place.

## The face

- **Map** — the docked star chart. Big clock + date up top, the minute's
  contract on the bottom panel, and the gold route sweeping to a new offer
  every minute. Both ends of that route name themselves on the map: the
  station you're docked at in gold, the minute's target in cyan. Each label
  picks from four spots around its marker, scored against the map edges, the
  route line, and the other label — so a name never lands on the road it
  describes. The panel's top edge is the fuel gauge: gold as far as the tank
  is full, faint the rest of the way, right where the contract it has to
  feed can see it.
- **Flight** (on the bell) — the run replayed as a cutscene: UNIVERSE and
  SHIP clocks ticking at their true relative rates.
- **Results** — pay, times, vignettes, license moments.
- **Day summary** — first glance after midnight: yesterday's closing rank,
  records broken, streak.
- **Tap/shake** — one gesture, two possible jobs. With the info overlay on
  (the default), a shake pops a stats panel over the map: rank, failures,
  max gamma, universe time, streak, records, and last night's sleep — the
  clock and contract chrome stay visible around it. Turn the overlay off and
  the same shake instead peeks sleep for six seconds in the pulse's slot.
  Never both: the card would only cover the peek.

If the face wasn't running (other watchface, watch off), missed bells are
simulated silently on return — the day's state always matches the time of
day, and daily-seed pilots stay comparable.

## Health, and chart-only mode

These are two independent switches, not one either/or.

**Health data** puts your body's numbers on the face. On the tall screens
(Emery) they cost the game nothing: a corner grid pairs three health rows
against three day rows across a hairline —

```
10:49   8,842 | MON
         6.3 km | 27
         68 bpm | 74°
```

— steps, distance, and pulse flush right against the rule, weekday, date,
and temperature flush left from it. Everything the game had to say is still
said: the station names itself on the map, the ledger rides the contract's
flavor line, and the fuel gauge moved to the panel's top edge. On the
smaller screens there isn't room for that, so health takes the line above
the gauge as it always did.

**Sleep borrows the step slot**, the way ActiveHour does it: until you've
passed the **wake threshold** (a settings slider, default 500 steps today),
that first row reads `7h 42m` instead of a step count — no label, since the
shape can only mean one thing. Once you're up and moving, steps take the
row back for the rest of the day. Same font, same baseline, so the slot
doesn't jump when it flips. With no sleep recorded there's nothing to show,
so steps simply keep the row. The shake still peeks sleep afterwards, but
only once the row has stopped showing it — a peek that echoed what was
already on screen would be no peek at all.

**Chart-only mode** is the quieter wrist: the star chart without the
economy. Ports still rotate every minute and the ship still hops at every
bell (flight cutscene included), but no pay, credits, or fuel are shown, and
the bottom panel becomes a plain identity card — `@station` over the
minute's target and its distance. The simulation keeps running underneath,
so the career is never lost.

Turn health on and the gold gauge becomes **the sparkline** — a
minute-by-minute trace of your past hour: one
x-pixel-column per minute, activity as the height, area under the curve
filled gold, capped by a gray ceiling line with 5-minute ruler ticks and a
full-height mark at the hour boundary. A glance shows the shape of your
hour — when you last got up, and for how long; a bump touching the ceiling
is a full minute of solid walking. (Daily step-goal progress lives on the
tap card.)

The sparkline inherits three hard-won lessons from
[ActiveHour](https://github.com/thejambi): minute-history records can be
`is_invalid` with garbage step counts; the newest ~15 minutes arrive in
delayed batches (hence a one-shot refetch just past the next quarter-hour);
and the live minute is tracked by diffing `health_service_sum_today()`, not
by re-querying history. A `DEV_FAKE_HEALTH` switch in face.c feeds synthetic
data, since the emulator has none.

## Settings (Clay, no hosted page)

Face mode (full game / chart only), health data on/off, run cadence,
dispatch strategy (selected /
selected-with-fallback / best pay / safest), cutscene verbosity, auto-upgrade
strategy, daily vs fixed seed, date format, battery & comms indicators, vibes
(always silent in Quiet Time), and weather.

Weather (current temperature, bottom-right corner) follows the ActiveHour
courtesies: **off by default** so the phone-location permission prompt never
fires unasked; the enabled check runs again immediately before any
geolocation call; and a manual location (city or postal code, resolved once
through Open-Meteo's geocoder and cached) bypasses phone location entirely.
Data is Open-Meteo — HTTPS, no API key — refreshed every 30 minutes, with
the last reading persisted on the watch and hidden once ~3 hours stale.

## Building

```
pebble build
pebble install --emulator basalt
```

Clay is vendored at `src/pkjs/clay.js` (the npm package's manifest predates
the flint/gabbro platforms). The sim core (`game.c`, `world.c`, `rng.c`,
`fastmath.c`) is vendored from the Lighthaul Pebble game and kept
world-generation-identical, so a given seed names the same stations here, in
the game, and on the web.

For emulator testing there's a `DEV_FAST_BELLS` switch in `scheduler.c` that
runs a bell every minute.
