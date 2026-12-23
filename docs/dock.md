# The Dock

10.6's applications minimize windows through the Dock: AppKit asks it, waits
for its answer, and only then orders the window out. With no Dock, every
minimize failed (`minimize failed (-4959)`) and the window stayed. Champagne
answers `com.apple.dock.server` natively (`src/services/dock/`) for the part
of the Dock applications need for that; there is no Dock to show, so a host
shows a minimized window its own way and asks for it back.

## The protocol

HIServices' CoreDock client speaks two MIG subsystems: DockServerDefs
(application to Dock, simpleroutines) and DockClientDefs (Dock to
application, 97000 on). The numbers were read from 10.6.7's HIServices.

| Message | Id | Body after the NDR record |
| --- | --- | --- |
| DSRegisterClient | 96519 | process serial number (high, low); a port descriptor: the client's port |
| DSMinimizeWindowWithTitle | 96507 | psn, window id, title length, transaction; the title (OOL) |
| DSRestoreWindowWithOrder | 96509 | psn, window id, order, relative window, transaction |
| SelectWindow | 97000 | window id |
| TransactionComplete | 97003 | window id, transaction, 1 if minimized (0: restored) |

* **Registering.** `CoreDockRegisterClientWithRunLoop` looks the Dock up
  (`bootstrap_look_up`); when it is there, the application registers its
  client port once at launch.
* **Minimizing.** `-[NSWindow _minimizeToDock]` sends
  DSMinimizeWindowWithTitle and waits up to two seconds on the client port.
  The Dock marks the window minimized in the WindowServer
  (`WindowServer::set_minimized`) and answers TransactionComplete with
  minimized 1; AppKit then orders the window out. The host's window update
  says `minimized`.
* **Restoring.** The host asks with `Display::Input::restore` (the browser's
  `ring.restore(id)`; `restore [WID]` in CHAMPAGNE_INPUT). The Dock sends the
  application SelectWindow, as its tile does; AppKit answers with
  DSRestoreWindowWithOrder, and TransactionComplete with minimized 0 has it
  order the window in. Ordering a window in ends its minimized state.
* **Picking a window.** A host with a taskbar brings a window to the front
  past the guest, and says so with `Display::Input::front`. The WindowServer
  activates the window's application (`WindowServer::bring_to_front`), and
  the Dock sends it SelectWindow, as a pick in its Dock menu does.

Other requests (tile pictures, titles, preferences) are not answered; a
routine among them fails as it would with no Dock. Minimizing several
windows at once (DSMinimizeManyWindowsWithTitle, Option-click) and
restoring several are not implemented yet.

`CHAMPAGNE_LOG=dock` logs the Dock's traffic; `tests/gui/run_minimize_test.py`
minimizes TextEdit's window by its button and by cmd-M and restores it.
