# Pasteboard

With `--clipboard`, 10.6's own pasteboard server, `/usr/sbin/pboard`, serves
the guest: launchd starts it when the first application looks up
`com.apple.pasteboard.1`, as on 10.6. `src/services/pasteboard/` shares the
general pasteboard with the host's clipboard, as text, both ways, on a display
that can (`Display::copied`: the Linux one).

Without it no program can copy or paste, in itself either. The same happens if
the server does not start: applications go on without it. If it hangs, with a
message left lying or nobody looking for one, launchd ends it and does not start
it again (`Bootstrap::allow`), and those that waited for it go on too. It hangs
when it has run for five seconds like that, or waited for fifteen for something
else (twice that until its first message). Time in which it could have run and
did not get to is not counted, so that a busy host hardly ever ends it.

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
| From the guest | A change by another process than the bridge's `pbcopy`: `Display::copying`, at once. When it is 250 ms old: `pbpaste`, then `Display::copied`, without a text if there is none. Lines that end in CR get LF. |
| To the guest | `Display::Input::paste_coming` when the user may be about to paste, then `paste` with the text: `pbcopy`. Until it is done, or for at most four seconds, a key with Command waits, and all input behind it. |

Text the guest itself copied is not set again when it comes back to be pasted:
it would lose its styles.

A text of more than 16 MB is not shared.

## Nothing older is pasted

What was copied before may be a password. So a side that cannot have what was
copied last has nothing, and not what it had:

- Something the guest copies that is no text, or that cannot be read, takes the
  host's clipboard all the same: there is nothing to paste there.
- If the host's clipboard has no text, or was cleared, or is not handed over in
  time, the guest's pasteboard is emptied when the user pastes.
- The host's text is not set over what the guest copied since the host was
  asked for it.
- A `pbcopy` that takes longer than ten seconds is ended, and so is one that is
  not done when the guest copies something. If its text comes after all, it is
  not taken for a copy of the guest's, and Command-V does not paste it. If it
  went over what the guest copied before that was read, neither side has it.
- Command-V is dropped if the host's text is not there after four seconds.
  (Paste from a menu is not held back.)

On Linux the display takes the clipboard as soon as the guest copies, before the
text is known; who reads it waits for that. A compositor takes a copy only from
the program that is used. One that it refuses is offered again at the next key
or press of a mouse button in the guest, and until then the guest gets nothing
of the clipboard's. Nobody says how old that is. So its text is read first: if
it is not what the clipboard had when it was last read, another program copied
it since, and the guest gets it instead.

The display takes the clipboard's text at Command-V or a press of a mouse button,
once for each new content, not as soon as another program copies something: the
guest sees only what the user may paste.

Without a display, what the guest copies is printed, and the input script's
`paste TEXT` is the host's clipboard (`paste` alone: it has no text).
`CHAMPAGNE_LOG=pasteboard` logs changes and transfers.

## Not there yet

Only text: no styles, pictures or files. Drags use pasteboards of their own,
which are not shared.
