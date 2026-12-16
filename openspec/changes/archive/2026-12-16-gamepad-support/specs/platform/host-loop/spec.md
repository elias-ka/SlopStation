# Spec Delta

## MODIFIED Requirements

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
