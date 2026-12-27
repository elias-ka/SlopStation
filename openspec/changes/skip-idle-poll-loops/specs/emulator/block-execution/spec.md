# Spec Delta

## ADDED Requirements

### Requirement: Pure wait loops fast-forward to the next scheduler deadline
A cached block whose taken branch targets its own first instruction and whose
instructions are side-effect-free SHALL fast-forward whole iterations to the
next scheduler deadline when an iteration leaves architectural state (general
registers, HI/LO, and pending loads) unchanged. The fast-forward SHALL consume
the same whole-iteration cycle total as repeated execution, SHALL NOT skip
side-effecting loads or writes, and SHALL leave devices to advance on their
scheduler deadlines.

#### Scenario: Poll loop skips a stable iteration
- **WHEN** a side-effect-free block ending in a taken branch to its own PC runs
  on the scheduled path and its architectural state after one iteration equals
  its state before the iteration
- **THEN** the runner advances cycles by whole loop iterations up to the CPU
  runner deadline and resumes the loop there

#### Scenario: Side-effecting loop is not skipped
- **WHEN** a polling block contains a store, a coprocessor/GTE write, a call,
  or a read from a side-effecting device register
- **THEN** the block executes normally without fast-forwarding

#### Scenario: Changing iteration is not skipped
- **WHEN** a polling block updates a loop counter or observes a changing value,
  so the architectural state after an iteration differs from before it
- **THEN** the block executes normally without fast-forwarding

#### Scenario: JIT and block paths preserve behavior
- **WHEN** the same polling program runs through the block interpreter and JIT
  paths
- **THEN** both exit the loop at the same scheduler event and reach the same
  architectural state as precise stepping
