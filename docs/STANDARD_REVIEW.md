# Developer review protocol

Configure the shared title pipeline with `SMSGG_BUILD_PURPOSE=developer` and
`CMAKE_BUILD_TYPE=Release`. Build purpose is separate from optimization. The
standard review target is enabled by default for developer purpose; player
purpose excludes both standard and legacy remote controls. Do not package a
developer build as a player artifact.

The shared diagnostics component owns JSON, TCP, endpoint publication and PNG
encoding. Engine callbacks run in `sms_services_frame`, including while paused.
No standard socket is created without the panel's review environment, and it
is created only after normal launcher Play.

For a prepared route, case `prepare` data names `route` (original route file)
and optionally `pause_frame` (unsigned frame number). The existing route loader
validates the original cartridge identity. Without an explicit pause frame,
the runtime pauses immediately after the route's final frame. Routes prepare
at launch; Restart relaunches through normal Play. A case without a route pauses
after its first presented frame and reports `cold_start`.

Host input stays suppressed through route completion and the prepared pause,
including any frames between the route's last event and its requested stop.
Resume releases route/script input providers, button overrides and pending
step/pause requests before reporting live input. Early Resume abandons pending
preparation and reports `cold_start`, never `route_done`. Capture uses the real
presented picture, including platform crop, GPU scale and window aspect fitting.
Closing the panel detaches; explicit quit requests normal runtime shutdown.
Normal recording/mod preferences retain their existing behavior.
