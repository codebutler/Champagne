# 0006: Kernel errors

**State:** accepted.

* BSD handlers throw `bsd::Errno{e}`; guest memory access throws
  `GuestFault`, which becomes `EFAULT`. The dispatcher turns both into the
  carry flag and errno. This keeps handlers short; exceptions cost nothing
  unless thrown, and they never cross the emulator's C frames (the gateway
  catches everything).
* The host layer returns `-errno` with Darwin values, translating from the
  host's on non-Darwin hosts.
* Darwin constants in `core/abi` carry a `k` prefix (`kENOENT`, `kO_CREAT`,
  `kEV_ADD`): host headers define the plain names as macros, which would
  silently substitute host values (different on Linux).
