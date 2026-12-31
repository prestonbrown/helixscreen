# Derive AmsAction from the backend's phase model

**Status:** steps 4 and 5 are open.

Shipped: the phase vocabulary, `OperationStep::coarse`, and the U1, AD5X IFS and tool changer
publishing their step's projection (`include/ams_backend.h#project_action`).

## Why

A backend describes its current operation twice: the coarse `AmsAction`, assigned by hand, and
the per-backend phase list (`OperationStepModel`). Nothing keeps them in agreement. The target
is the phase model as the source of truth, with `AmsAction` only a derived projection.

## Open steps

4. Give the remaining backends a phase model, or leave them on direct assignment permanently
   where the firmware reports no phases:
   - ACE (a status word only), OpenAMS (`ready` / `loaded` only), QIDI Box (a `tool_change`
     variable and blocked slots): no phases.
   - CFS synthesizes CUTTING, UNLOADING, LOADING, PURGING into the action. A declared Cut,
     Retract, Feed, Purge model would project what it assigns.
   - AFC has a narration template; `ToolchangePhase` has no `coarse` yet. Its status string
     and console lines are independent sources and can disagree.
   - Happy Hare looks its phase up from the action, so deriving the action from the phase
     runs backwards: it stays on direct assignment.
5. Remove `action_tracks_step_operation()` and the sidebar's "projects X but the backend
   assigned Y" debug line, and rename `system_info_.action` to what it is, the backend's
   operation state.

## What steps 1-3 taught

- **The hand assignment is not dead, so step 5 cannot delete it.** The U1 parser closes an
  operation by matching LOADING / UNLOADING, and the tool changer's `was_mid_operation` tells
  a closing grip from a resting gripper. The projection applies where the action is published,
  never to that state.
- **The closing Grip frame reads IDLE on purpose.** Projecting it would leave the machine busy
  until another frame parks the phase, and Moonraker republishes only what changed. The
  sidebar's disagreement line therefore fires on that frame.
- `AmsBackendToolChanger::get_operation_step_model()` is not a pure query: it snapshots latches
  its later phase resolution depends on. Do not call it to derive an action.
- **The U1 cannot be verified under `--test`:** `HELIX_MOCK_AMS=snapmaker` builds
  `AmsBackendMock`, which has no step model. On a U1, check "Heating..." and the heat glow on
  the Heat step and "Purging" on Purge, and whether a runout sensor edge during Heat or Purge
  (no longer suppressed) causes a false fault.
- A purge is an operation, so an externally started one whose first action is PURGING shows the
  step bar (`include/ams_types.h#ams_action_is_filament_operation`).
