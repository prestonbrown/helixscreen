# Nozzle size per head: hardware checks

Status: built and documented (`docs/devel/TOOL_ABSTRACTION.md` § "Nozzle size"). The hardware
checks are open. Each device step is confirmed with Preston: a restart is a printer action.

- K2 Plus: the command path, read back live and after a restart.
- Q2 or the V0: the config edit path, with restart and revert.
- Snapmaker U1: its diameter and flow type calls behave as the firmware's own screen does.
