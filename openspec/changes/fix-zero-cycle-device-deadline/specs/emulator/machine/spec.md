# Spec Delta

## ADDED Requirements

### Requirement: Zero-cycle device deadlines make progress
When a device reports a next event of zero cycles at the current CPU cycle, a
scheduled run SHALL service that event at the current cycle and make progress
instead of repeatedly selecting the same deadline without advancing.

#### Scenario: Zero-cycle DMA retry
- **WHEN** an MDEC-out DMA wait is active with zero remaining cycles
- **THEN** the scheduler ticks the DMA at zero cycles and either completes the
  transfer or re-arms the retry with a future deadline

#### Scenario: Zero-cycle MDEC macroblock
- **WHEN** MDEC decoding has accumulated a full macroblock budget at the
  current cycle
- **THEN** the scheduler drains the macroblock at that cycle and updates the
  MDEC deadline
