# Design

`ps1_docs/sio/serialinterfacessio.md` defines CTRL bit 6 as an SIO0 port reset:
it clears MODE/CTRL/BAUD, aborts any byte in flight, clears sticky SR flags,
and empties receive data. There is no reset wire to the controller; the
controller's configuration-mode watchdog (`controllers-configuration-commands.md`)
and the power-on/machine reset are what return a pad to digital mode.

`sio0_reset` therefore remains the machine power/reset path and resets both
SIO0 registers and attached device state. `sio0_write_ctrl` now calls a new
`sio0_port_reset` for CTRL bit 6. That helper clears the SIO0 registers,
`irq`, `ack`, `rx_pending`, and `irq_wait_cycles`, then calls
`sio0_begin_packet`, which aborts the active device transaction by resetting
pad packet framing and memory-card protocol state while preserving controller
configuration mode, analog/digital mode, lock, actuator map, rumble flags, and
the card image. The stale receive byte is left intact, matching the documented
"reading DR while empty can still return bytes from before the reset" behavior.

No heap or arena layout changes are needed. The controller watchdog timer is
still not modeled; games that communicate regularly (including Spyro, which
resets the port before each packet) are unaffected.
