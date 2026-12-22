# Spec Delta

## MODIFIED Requirements

### Requirement: Queued audio is restored to a target

The host SHALL report the number of frames queued ahead of the device. A field
that begins below the three-field target SHALL cause the machine to produce the
deficit during that field in CPU-progress chunks, so SPU register writes and
key-on/key-off ordering inside the field are preserved. A queue above the
configured maximum SHALL be trimmed to the target.

#### Scenario: A deficient queue is topped up
- **WHEN** a field begins with 1470 frames queued and the target is 2205
- **THEN** the machine produces the 735-frame deficit across the field as guest code runs

#### Scenario: SPU register writes within a field stay ordered
- **WHEN** guest code keys a voice on and later keys it off during the same field while audio is requested
- **THEN** the produced chunks process the key-on before the key-off instead of collapsing both to one sample tick

#### Scenario: A field slower than real time is covered
- **WHEN** a field takes 40 ms and three fields are buffered
- **THEN** playback continues through the field without an underrun and the next field restores the target

#### Scenario: A drained queue recovers
- **WHEN** a stall empties the queue
- **THEN** the following fields produce the deficit until the queue returns to the target

#### Scenario: Surplus is trimmed
- **WHEN** the queue grows beyond the maximum while frames are being delivered
- **THEN** the oldest frames are discarded until the queue returns to the target

#### Scenario: Steady state holds the target
- **WHEN** fields complete at the device's rate for several seconds
- **THEN** the queue stays within one field of the target and no frames are trimmed
