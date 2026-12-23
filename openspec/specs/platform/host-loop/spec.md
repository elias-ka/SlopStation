# platform/host-loop Specification

## Purpose

Defines the boundary between the host window loop and emulation: which thread
owns the window, the machine, the audio device, and input, how a finished frame
crosses between them, and how the pair shuts down without losing the game or
its sound.

## Requirements

### Requirement: The window loop and emulation run on different threads

While a machine is running, the host SHALL own the window, renderer, texture,
and event pump on the main thread, and SHALL run the machine, the host audio
clock, and frame capture on a worker thread. The threads SHALL share only
published frames, an input snapshot, and lifecycle signals.

#### Scenario: Dragging the window keeps the game running
- **WHEN** the user drags the window's title bar
- **THEN** the worker keeps emulating and producing audio while the window moves

#### Scenario: A slow presenter does not slow emulation
- **WHEN** presentation takes longer than one emulated field
- **THEN** the worker keeps its field cadence and the presenter drops the frames it could not show

### Requirement: A blocked event loop does not stop audio or emulation

The host SHALL continue emulation and audio production while the main thread is
inside an operating-system move, resize, or menu loop. Presentation SHALL
resume with the newest published frame when the loop returns.

#### Scenario: Audio is continuous during a drag
- **WHEN** a title-bar drag lasts longer than the audio queue target
- **THEN** the device queue keeps receiving frames and no silence gap is inserted

#### Scenario: The picture resumes at the live frame
- **WHEN** a drag ends
- **THEN** the first presented frame is the newest completed frame, not the one from when the drag began

#### Scenario: The window stays responsive during boot
- **WHEN** the BIOS boot runs for about a second before the first game frame
- **THEN** the window keeps processing events and is not reported as unresponsive

### Requirement: Frames are published latest-wins

The worker SHALL publish only complete frames, and the main thread SHALL present
the newest published frame. A frame the presenter cannot show SHALL be dropped
rather than queued.

#### Scenario: A stalled presenter drops frames
- **WHEN** the main thread has not presented for several fields
- **THEN** it presents only the newest frame when it resumes

#### Scenario: No partial frame is presented
- **WHEN** the worker publishes a frame
- **THEN** the main thread never uploads a buffer that is still being written

### Requirement: Controller input crosses as a snapshot

The host SHALL sample each controller port's complete pad state (buttons,
analog axes, and any pending Analog request) at least once per emulated field
independently of presentation, and publish each port's snapshot for the
worker. The worker SHALL read the newest sampled state for the addressed port
when the emulated controller is polled.

#### Scenario: A key press reaches the next poll

- **WHEN** a key is pressed and the event loop pumps
- **THEN** the next controller poll observes the new state

#### Scenario: A gamepad press reaches the next poll

- **WHEN** a gamepad button is pressed or a stick moves and the event wait wakes
- **THEN** the next poll of that gamepad's port observes the new state without waiting for the wait timeout or a presented frame

#### Scenario: A press during presentation reaches the next poll

- **WHEN** a key or gamepad button is pressed while the main thread is blocked presenting a frame
- **THEN** the next controller poll still observes the new state without waiting for presentation to finish

#### Scenario: The last snapshot is used during a move

- **WHEN** the window is inside a native move loop
- **THEN** the worker keeps sampling the last published snapshot

#### Scenario: Ports publish independently

- **WHEN** one port's sticks or buttons change while the other port stays untouched
- **THEN** the worker observes the new state on the first port and the unchanged snapshot on the second

### Requirement: Shutdown stops the worker first

The host SHALL signal the worker to stop, wait for it to finish, and only then
destroy the audio stream, window, renderer, and SDL. A worker failure SHALL end
the session without hanging.

#### Scenario: Closing during a drag exits
- **WHEN** the user closes the window while it is being moved
- **THEN** the process still stops the worker and exits cleanly

#### Scenario: A failed sideload ends the run
- **WHEN** the worker cannot load the PS-EXE
- **THEN** the main loop stops, the worker is joined, and the run reports failure

### Requirement: Headless runs stay single-threaded

A run with no window SHALL NOT create a worker thread, so headless captures and
machine timing stay deterministic.

#### Scenario: A headless capture has no worker
- **WHEN** the emulator runs headless
- **THEN** the machine advances on the calling thread with no worker thread created

#### Scenario: Cycle-mode captures are unchanged
- **WHEN** the audio suite captures with the cycle clock after this change
- **THEN** the WAV content matches the pre-change baseline

### Requirement: The worker exists only while a machine runs

The host SHALL create the emulation worker when a machine starts and SHALL have
no worker thread while the launcher is shown, so the launcher runs entirely on
the main thread.

#### Scenario: Launcher has no worker

- **WHEN** the application starts in the launcher state
- **THEN** no emulation worker thread exists

#### Scenario: Returning to the launcher joins the worker

- **WHEN** the user returns to the launcher from a running game
- **THEN** the worker is joined before the machine is destroyed and the launcher is shown

### Requirement: Pausing joins the worker and resuming restarts it

Pause SHALL stop and join the worker, and resume SHALL start a new worker over
the same machine, which continues from the point where it stopped.

#### Scenario: Pause stops production

- **WHEN** a game is paused
- **THEN** the worker is joined and no further emulated fields or audio are produced

#### Scenario: Resume keeps the machine

- **WHEN** a paused game is resumed
- **THEN** a new worker runs the same machine without rebuilding it or reloading media

### Requirement: The window keeps presenting without a new frame

The host SHALL present when a new frame is published or the shell interface
needs a redraw, and SHALL keep the last completed frame visible when no new
emulated frame is pending. The host SHALL NOT need to present redundantly on
every main-loop iteration.

#### Scenario: A paused game stays visible

- **WHEN** the game is paused and the window is redrawn
- **THEN** the last completed frame is drawn again with the shell interface above it

#### Scenario: The launcher draws with no frame at all

- **WHEN** no emulated frame has ever been published
- **THEN** the host still presents the window and its shell interface

### Requirement: Short keyboard taps survive snapshot quantization

The windowed host SHALL retain each mapped keyboard key-down edge in the
published port-1 pad snapshot for a bounded minimum interval even if the key is
already released before the next sample, so a tap that starts and ends between
two samples is observed by at least one controller poll. Retained edges SHALL
expire without replaying later, SHALL NOT queue repeated presses, and SHALL be
discarded when the shell captures the keyboard or when a session stops or
resets.

#### Scenario: Tap between samples is observed

- **WHEN** a mapped key is pressed and released between two published snapshots
- **THEN** the next published port-1 snapshot reports that button pressed for
  the remainder of the bounded interval, then released on a later snapshot

#### Scenario: Held key release is not delayed past the bound

- **WHEN** a mapped key has been held longer than the bounded interval and is
  then released
- **THEN** the next published snapshot reports the button released

#### Scenario: Shell capture does not leak into the game

- **WHEN** the shell has keyboard capture and a mapped key is pressed and
  released
- **THEN** port 1 stays released while capture is active and no retained press
  appears after capture ends

#### Scenario: Session stop or reset drops retained presses

- **WHEN** a session stops, pauses, or resets while a retained press is pending
- **THEN** no retained press appears after the session stops or when a later
  session starts
