# Pasteboard

With `--clipboard`, 10.6's own pasteboard server, `/usr/sbin/pboard`, serves
the guest: launchd starts it when the first application looks up
`com.apple.pasteboard.1`, as on 10.6. `src/services/pasteboard/` shares the
general pasteboard with the host's clipboard, as text, both ways, on a display
that can (`Display::copied`: the Linux one).

Without it no program can copy or paste, in itself either. The same happens if
the server does not start: applications go on without it.

## Knowing that something was copied

CFPasteboard keeps the state of every pasteboard in shared memory
(`CFPBS:<session>:`) that all applications map: for each its name, change count
and the process that last put something there. The bridge reads the general
one's change count (CoreFoundation 550.42; the offsets are in
`pasteboard.cpp`). It writes nothing there.

## The text

Types and encodings are left to 10.6's tools. `pbpaste` prints the
pasteboard's text and `pbcopy` sets it, both in UTF-8 (`LANG`). Loading one
takes a second or two, so a spare of each waits: `pbcopy` for its input,
`pbpaste` for launchd's answer to its look-up of the pasteboard server. The
first spares start five seconds after the applications have the pasteboard.

| | |
|---|---|
| From the guest | A change by another process than the bridge's `pbcopy`, 250 ms old: `pbpaste`, then `Display::copied`. Lines that end in CR get LF. |
| To the guest | `Display::Input::paste_coming` when the user may be about to paste, then `paste` with the text: `pbcopy`. Until it is done, or for at most four seconds, a key with Command waits, and all input behind it. |

Text the guest itself copied is not set again when it comes back to be pasted:
it would lose its styles. Nor is the host's text set over something the guest
copied a moment ago that the host does not have yet.

A text of more than 16 MB is not shared.

On Linux the display takes the clipboard's text at a key with Command or a
press of a mouse button, once for each new content, not as soon as another
program copies something: the guest sees only what the user may paste.

Without a display, what the guest copies is printed, and the input script's
`paste TEXT` is the host's clipboard.
`CHAMPAGNE_LOG=pasteboard` logs changes and transfers.

## Not there yet

Only text: no styles, pictures or files. Drags use pasteboards of their own,
which are not shared.
