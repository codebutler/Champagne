# Snow Leopard (10.6.7 x86_64) WindowServer client protocol, as seen from CoreGraphics

Companion to the 10.5.4 PPC document (`usermode/docs/cgs-protocol.md`). The focus here is on what is
**different** in 10.6 x86_64. Everything not mentioned works as in 10.5.

Source: CoreGraphics 10.6.7, x86_64 slice. Client stubs are `__CGS<Name>`, server stubs `__X<Name>`, and
server implementations `__CGX<Name>`, all in the same dylib as before. The rendering layer lives in
`CoreGraphics.framework/Resources/libRIP.A.dylib`.

Labels:
* **[V]** verified by running the real code in unicorn (x86_64).
* **[S]** verified by reading the disassembly of both the client and the server.
* **[I]** inferred.
* **[?]** a guess.

## 0. Key facts and the biggest differences from 10.5

| topic | 10.5.4 PPC | 10.6.7 x86_64 |
|---|---|---|
| version check 29000 | major/minor 351.31 | **545.0** (`CoreGraphicsVersionNumber` = 545.0) [V] |
| allegiance word | `'ppc '`; `'i386'` means "swap" | the real server sends `'i386'` (0x69333836). The client sets `gCGShmemSwapRequired` only when it sees **`'ppc '`**. Send anything else. [S] |
| byte order | MIG bodies BE; shmem records LE; regions in shmem BE | **everything little-endian** (native), *except the CGEvent payload in datagrams, which is still big-endian* [V] |
| NDR record | 8 zero bytes | `00 00 00 00 01 00 00 00` [V] |
| descriptors | 12 bytes each | port descriptor 12 bytes (`u32 name, u32 pad, u16 pad, u8 disposition, u8 type=0`); OOL / OOL-ports descriptor **16 bytes** (`u64 addr, u8 dealloc, u8 copy, u8 pad, u8 type, u32 size`). The type byte is at +11 in both. Messages carrying OOL data shift by +4 per descriptor; all others keep the 10.5 byte offsets. [V] |
| window creation | `CreateWindow` 29206 → wid, then `GetWindowInfo` 29282 | **`CreateWindowInline` 29588 / `CreateWindow` 29587**. One reply carries **infoRef, lockRef and wid**. 29206 is now the old `NewWindow`, which this client never sends. [V] |
| ids ≥ 29421, plus some in 298xx | | **renumbered**: 220 names moved. For example SetConnectionProperty 29425→**29428**, CacheCreate 29469→**29472**, SetPrimaryConnection 29480→**29483**, ShapeWindow(Inline) 29540/1→**29543/4**, GetDisplayRotation→**29878**, GetDisplayIsLCD→**29879**, GetEventSourceState→**29876**. See `id_map_10.5_to_10.6.txt`. |
| window info record | 0x9c bytes | **0xb8 bytes**. Fields from 0x18 onward move **−4** (the "level offset" word is gone). [V] |
| window pixel depth | 4 (BE xRGB) | the real server sends **0x1004** (byte-swapped, i.e. little-endian xRGB, **memory bytes B,G,R,x**). 4 still works and means memory bytes x,R,G,B. [S] |
| connection shmem | mapped RW | mapped **RO** ("connection.RO"). Word 0 is still the pending stream byte count. [S] |
| scoreboard | display selector at 0x2E1, cursor at 0x2A8 | **grown**: cursor at **0x3B8/0x3BC**, display selector at **0x3F1** (see §3.3) [S] |
| display table records | 0x13C bytes | **0x150 bytes**. Layout is identical up to 0x138; +0x13C is a new color profile ID. [S] |
| CGSEventRecord | 0xcc bytes | **0xf0 bytes**, with doubles for locations. This record is internal: the wire format is unchanged. [V] |

**Total: 509 MIG routines in six subsystems.**

| subsystem | ids | change |
|---|---|---|
| CGXRendezvous | 29000–29008 | 3 new: ReleaseSession, SwitchConsoleToSession, SessionFullScreenAppPid |
| CGXServices | 29200–29588 | |
| CGXWindowServer | 29800–29913 | |
| CGXEventTap | 30000–30001 | |
| CGXSpinControl | 1–2 | |
| CGDebugCGDebugging | 1337–1340 | server only |

The full table is in `subsys.txt`.

**Verification of the routine table.** Every client stub was run against its server stub (method of the
10.5 work, ported to x86_64; see §10):
* **451** request/reply pairs complete the round trip and the client returns 0.
* **50** routines are simpleroutines.
* Failures:
  * 29211 OrderWindowList: the counts must be small. It was re-run by hand with n=3 and verified.
  * 29532, 29579, 29899: these replies carry a polymorphic OOL that the harness could not satisfy.
  * 1337–1340: no client stub exists.

**Verification of the templates.** Replies built purely from `cgs_routines.py` (outputs zeroed) are
accepted by 430 client stubs. The 7 that reject them have variable-size inline replies and are marked
`var`: 29253, 29310, 29430, 29532, 29579, 29820, 29899. [V]

MIG conventions are unchanged otherwise:
* reply id = request id + 100;
* the client checks the exact `msgh_size`;
* an error reply is 36 bytes (header, NDR, RetCode ≠ 0);
* requests use bits 0x1513, or 0x80001513 when complex; simpleroutines use 0x13 / 0x80000013.

**One new rule.** A complex reply has an NDR record **only if it has inline fields after the
descriptors**. For example, SessionDeathWatchPort, ServiceForDisplayNumber and GetServerThread replies are
40 bytes: header, count, one port descriptor, and nothing else. [V]

## 1. Bootstrap, version check, allegiance

**Bootstrap names** are unchanged [S]. `_lookupServerPort` does:
1. `task_get_special_port(BOOTSTRAP)`;
2. `bootstrap_look_up("com.apple.windowserver.session")`;
3. on failure, `CGSLookupServerRootPort` → `"com.apple.windowserver.active"` (and `"com.apple.windowserver"`
   for root only).

`CGSEventServerPort` and `CGSLookupServerPort` also use `SessionDeathWatchPort` (29004).

**`GetCoreGraphicsServerVersion` 29000.** `connectAndCheck` sends it to the bootstrap port [V, layout; S, logic].

* **Request** (36 bytes): NDR @24, pid @32.
* **Reply** (64 bytes, complex):

  | offset | field | value |
  |---|---|---|
  | 24 | descriptor count | 1 |
  | 28 | port descriptor (12 bytes): session service port | name @28, disposition byte @38, type byte @39 = 0 |
  | 40 | NDR | |
  | 48 | major | **545** |
  | 52 | minor | **0** |
  | 56 | allegiance | anything except 0x70706320. The real server sends `'i386'` = 0x69333836. |
  | 60 | flag | 1 |

* **Mismatch.** If the major/minor pair differs, the client logs the message, destroys the port and
  returns 0x3f0, and `CGSServerPort` calls **`exit(1)`**. That is skipped only if the user default
  `CGWSAllowVersionMismatch` is true.
* **The flag.** As in 10.5: if the returned port differs from the queried port *and* the flag is 0, the
  client runs `appPermittedToConnectOrLaunch`. Return the same port and flag = 1.

After connecting, `CGSServerPort` reads two Info.plist booleans from the main bundle:
`CGDisableCoalescedUpdates` and `CGEnableWindowDoubleBuffering`. These set globals that `CGSNewConnection`
later sends as connection properties (29428). [S]

## 2. Connection

### 2.1 `NewConnectionPort` 29801

**Call:** `CGSNewConnection` → `__CGSNewConnectionPort(serverPort, eventPort, getpid(), procName,
haveOtherConns, grandfathered, &conn->port(+0x30), &cid, &shmemRef)`. [S]

**Request** (complex; 72 bytes in the harness; really `0x44 + round4(strlen+1)`, at most 0x444):

| offset | field |
|---|---|
| 24 | descriptor count = 1 |
| 28 | port descriptor: **event port** (MAKE_SEND 0x14 when made by the client; received as 0x11) |
| 40 | NDR |
| 48 | pid |
| 52 | MIG string offset 0 |
| 56 | count |
| 60 | bytes, padded to 4 |
| then | `u32 flagA` |
| then | `u32 flagB` |

**Reply** (60 bytes, complex): **unchanged from 10.5**. [V]

| offset | field |
|---|---|
| 24 | descriptor count = 1 |
| 28 | port descriptor: **connection port** |
| 40 | NDR |
| 48 | cid |
| 52 | shmem ref `{u32 id, u32 off}` |

**Client behaviour** [S]:
* The connection object is `calloc(0x118)`:

  | offset | field |
  |---|---|
  | +0x18 | cid |
  | +0x30 | connection port |
  | +0x34 | event port |
  | +0x38 | port stream (`CGSOpenPortStream`) |
  | +0x70 | shmem ref |
  | +0x78 | shmem pointer |

* The shmem is resolved **read-only** ("connection.RO"). If the resolve fails, the connection is
  destroyed.
* The client then sends `SetConnectionProperty` **29428** up to three times. Each is sent only when the
  matching global is set (swap required, deferred updates disabled, double buffering enabled).
* It posts the local connection notification.
* `_CGSDefaultConnection` then sends `SetPrimaryConnection` **29483**.

Both 29428 and 29483 can be answered with a 36-byte RetCode 0 reply. 29428 request: NDR @24, targetCID
@32, then two MIG strings `{off, cnt, bytes}` starting @36.

### 2.2 Shared memory: `MapShmem` 29831 (unchanged byte layout) [V]

* **Request** (56 bytes, complex):

  | offset | field |
  |---|---|
  | 28 | port descriptor: **task port** |
  | 40 | NDR |
  | 48 | shmemID |
  | 52 | mode (1 = RO, 2 = RW) |

* **Reply** (52 bytes):

  | offset | field |
  |---|---|
  | 32 | RetCode |
  | 36 | **u64 address** (the full 64 bits are used now) |
  | 44 | u32 size |
  | 48 | u32 flag |

* A reference is `(u32 id, u32 offset)`. On x86_64 the client passes it in one 64-bit register: id in the
  low 32 bits, offset in the high 32 bits.
* `CGSResolveShmemReference(ref, mode, name)` maps each id once and returns `addr + off`.
* Related routines:

  | id | routine | layout |
  |---|---|---|
  | 29828 | CreateShmem | request: port descriptor = task, then 5 ints. Reply 48 bytes: u64 address @36, u32 shmem id @44. |
  | 29829 | ReleaseShmem | |
  | 29830 | GetShmemSize | |
  | 29832 | UnmapShmemList | |

### 2.3 Connection shmem (RO)

* `+0` is a u32 LE: **bytes pending in the event stream**, including the 8-byte datagram headers.
  `_snarfEvents` reads it from `conn+0x78`. [S]
* The server owns this word and must lower it when the data is handed out. The client cannot write it,
  because the mapping is RO.

## 3. Displays, scoreboard

### 3.1 Init (`_initCGDisplayState`) [S]

1. `CGSScoreboard()`: `GetEventShmem` **29833**. Reply 44 bytes, ref @36. The client resolves it RO as
   "eventStream.RO".
   * **The display-set selector is now `scoreboard + 0x3F1`** (it was 0x2E1). Keep it 0.
2. `GetDisplayShmem` **29835**. Reply 60 bytes, refs @36, @44 and @52:
   * ref @36: "displayState.RW", a 16-byte zeroed RW lock;
   * ref @44: displayInfo[0] RO;
   * ref @52: displayInfo[1] RO, which may be id 0.

### 3.2 Display table (RO) [S]

**Header** (0x20 bytes, unchanged):

| off | meaning |
|---|---|
| 0x00 | count |
| 0x04 | DisplayChangedSeed |
| 0x08 | DisplayMappingChangedSeed |
| 0x0C | **DisplaySynchronizeSeed** (see §5.4) |
| 0x10 | geometry seed |
| 0x18 | u8 debug flag (keep 0) |

**Records** start at 0x20 with a **stride of 0x150** (was 0x13C). Server-side `CGXVirtualDisplayROInfo`
allocates `0x20 + n*0x150`.

All offsets checked in 10.6 match the 10.5 table:

| off | field |
|---|---|
| 0x000 | display id |
| 0x004 | mode number; the 200-byte mode description runs 0x004–0x0CB (depth @0x14, rowbytes @0x18) |
| 0x0CC | fb offset |
| 0x0D0 | f32 bounds |
| 0x0E0 | f32 hw bounds |
| 0x0F4 | mirror master |
| 0x0F8 | primary |
| 0x0FC–0x108 | unit, vendor, model, serial |
| 0x10C | online |
| 0x10D | active |
| 0x10E | main |
| 0x10F–0x117 | flags (0x115 selects hw bounds; keep 0) |
| 0x120 / 0x124 | rowbytes-related |
| 0x12A | u8 |
| 0x12C | stereo |
| 0x12D | shadow buffer (keep 0) |
| 0x134 | u32 |
| 0x138 | u32 rotation |
| **0x13C** | **u32 color profile ID** (new). **Use 0**: the client then skips `CGSColorProfileCreateWithColorProfileID`'s server calls. [S for 0 → early out; I for the effect] |
| 0x140–0x14F | unknown, keep 0 |

The mode description layout and the IOFlags rule (bit 0 set, 0x1080 clear) are unchanged. [I; same reply
size, 236 bytes]

**Display MIG calls:**

| id | routine | notes |
|---|---|---|
| 29810 | MapFramebuffer | request: port descriptor = task @28, NDR @40, display @48. Reply 64 bytes: u64 address @36, u64 size @44, u64 offset @52, u32 flag @60. Unchanged. |
| 29807 | DisplayModeDescription | |
| 29812 | NumberOfDisplayModes | |
| 29813 | GetSizeOfDisplayTransfer | |
| 29817 | ServiceForDisplayNumber | reply 40 bytes, port only |
| 29878 | GetDisplayRotation | moved |
| 29879 | GetDisplayIsLCD | moved |
| 29819 | GetShadowShmemForDisplay | sent only if record +0x12D is set |
| 29836 | GetServerThread | sent only when a shmem lock is contended; with all-zero locks, never [S] |

### 3.3 Scoreboard (RO page) [S, from the accessor functions]

| off | meaning | 10.5 |
|---|---|---|
| 0x17C | used by CGSCreateKeyboardEventOfLength | |
| 0x180 | event-source **state id** (0 for the scoreboard) | 0x174 |
| 0x188 + b | mouse button b down | 0x17C |
| 0x1A8 + i | modifier state | 0x19C |
| 0x1B4 + kc **and** 0x2B4 + kc | key down. `CGSInputKeyState` ORs the two arrays. | 0x1A4 |
| 0x3B4 | u8 state valid (set 1) | 0x2A4 |
| **0x3B8 / 0x3BC** | f32 cursor x / y | 0x2A8 / 0x2AC |
| 0x3C0 | current event flags | 0x2B0 |
| 0x3C4 | keyboard seed | 0x2B4 |
| 0x3C8 | cursor seed | 0x2B8 |
| 0x3CC | key translation table data | |
| 0x3D4 | custom UI version | |
| 0x3D8 + n | server-op-state bytes; 0x3DA = displays asleep, keep 0 | 0x2C8 |
| 0x3EC / 0x3ED | hw cursor / screen watcher | |
| 0x3EF | secure input | |
| 0x3F0 | zoomed | |
| **0x3F1** | display-table selector | 0x2E1 |

`GetEventSourceState` (29876) records use the same layout: `+0x180 == id` and `+0x3B4 != 0`.

## 4. Windows

### 4.1 Creating: `CGSNewWindowWithOpaqueShape` → `CreateWindowInline` 29588 / `CreateWindow` 29587 [V layout; S logic]

**Call:**

```
CGSNewWindowWithOpaqueShape(cid, backingType, float x (xmm0), float y (xmm1),
                            shape, opaqueShape, options, tags*, tagBits >= 32, &wid)
```

It offsets the shape by (x, y) and sends:

```
__CGSCreateWindowInline(connPort, type, shapeInts*, nShape, opaqueInts*, nOpaque, options, tags[2],
                        &infoRef, &lockRef, &wid)
```

`CreateWindowInline` is used when both region byte counts are ≤ 0x3fff; otherwise the OOL `CreateWindow`.
**Type 1 becomes 2** unless `sCGSEnableRetainedWindows` is set.

**`CreateWindowInline` 29588 request** (not complex):

| offset | field |
|---|---|
| 24 | NDR |
| 32 | type |
| 36 | nShape |
| 40 | `nShape` int32 words |
| then | nOpaque |
| then | `nOpaque` int32 words |
| then | options |
| then | tags[0] |
| then | tags[1] |

**`CreateWindow` 29587 request** (92 bytes, complex):

| offset | field |
|---|---|
| 24 | descriptor count = 2 |
| 28 | OOL shape: `{u64 addr, 0, copy=1, 0, type=1, size=n*4}` (16 bytes) |
| 44 | OOL opaque shape (16 bytes) |
| 60 | NDR |
| 68 | type |
| 72 | nShape |
| 76 | nOpaque |
| 80 | options |
| 84 | tags[0] |
| 88 | tags[1] |

**Reply, both forms** (56 bytes, not complex):

| offset | field |
|---|---|
| 24 | NDR |
| 32 | RetCode |
| **36** | infoRef `{id, off}` (window.RO) |
| **44** | lockRef `{id, off}` (window.RW) |
| **52** | wid |

**Client behaviour:**
* The client resolves both refs immediately. If either fails or is id 0, it sends `TerminateWindowList`
  (29207) and returns an error.
* **So the server must create the info and lock records at window-creation time.** `GetWindowInfo` 29282
  (reply 52 bytes: refs @36/@44) is still used by `__CGSBindWindow`, but only for windows the client did
  not create itself.
* The client window object is `calloc(0x1e0)`:

  | offset | field |
  |---|---|
  | +0x20 | wid |
  | +0x24 | cid |
  | +0x3c | backing type |
  | +0x44 / +0x50 | infoRef / info pointer |
  | +0x58 / +0x60 | lockRef / lock pointer |
  | +0x70..0x88 | bounds (doubles) |
  | +0xc8 | pthread mutex |
  | +0x108 | cond |
  | +0x168 / +0x178 | backing info / guard pointers |
  | +0x188 | rowbytes |
  | +0x190 | pixel base |
  | +0x1a0 | pixel shmem id |
  | +0x1a8 | acceleration hint: 1 if options & 0x40, 2 if options & 0x80, else 0 |

* The client also calls `CGSUpdateDebugOptions` → **`GetDebugOptions` 29822** (reply 40 bytes, u32 @36).
  **Reply 0.** A non-zero value turns on CG debug painting. It is retried each time until it succeeds.

**Options AppKit passes** (`_NSCreateWindowWithOpaqueShape2`, AppKit-1038.35) [S]:

| bit | meaning |
|---|---|
| 0x1 | opaque utility window |
| 0x2 | one-shot |
| 0x40 | `preferredBackingLocation` = VideoMemory |
| 0x80 | `preferredBackingLocation` = MainMemory |
| 0x80000 | Carbon deferred ordering |

The default backing location (0) sets neither 0x40 nor 0x80.

**Region data** has the same band format as 10.5, but **native little-endian int32**, both in messages and
in shmem. A single rectangle is `80000000 2 Y0 4 X0 X1 Y1 2 7fffffff` (as LE words). [V via
`__CGSNewRegionFromShmemData` in the lock test]

### 4.2 Window info record (window.RO, 0xb8 bytes, LE)

**Real server (`CGXNewWindow`, `_CGXGeometryUpdate`) [S]; client reads verified by running
`__CGSLockWindow` [V].**

| off | type | meaning | 10.5 off | fake value |
|---|---|---|---|---|
| 0x00 | u32 | wid | 0x00 | wid |
| 0x04 | u32 | owner cid | 0x04 | cid |
| 0x08 | u32 | display id for a direct-to-FB window; 0 = normal | 0x08 | **0** |
| 0x0c | u8 | ordered in | 0x0c | 1 when shown |
| 0x0d | u8 | (0) | | 0 |
| 0x0e | u8 | release backing on order-out | | 0 |
| 0x0f, 0x10 | u8 | 1, 1 (send-exposed, …) | same | 1, 1 |
| 0x12 | u8 | has alpha plane (`CGXCreateWindowAlphaPlane`) | 0x12 | 0 |
| **0x14** | u32 | **level** (`CGXSetWindowLevel`) | 0x14 | level |
| **0x18** | u32 | 1 if backing type is 2 or 3 (buffered) | 0x1c | 1 |
| **0x1c** | u32 | **depth code**: display depth (4) \| 0x1000 unless the connection is big-endian | 0x20 | **0x1004** (or 4) |
| **0x20** | u32 | display depth (4) | 0x24 | 4 |
| **0x24** | f32 | alpha (`CGXSetWindowListAlpha`) | 0x28 | 1.0 |
| **0x2c / 0x30, 0x34** | ref, u32 len | visible region | 0x30 | |
| **0x38** | u32 | visible seed | 0x3c | |
| **0x3c / 0x40, 0x44** | ref, len | dirty region (len 0 is fine) | 0x40 | |
| **0x48** | u32 | dirty seed | 0x4c | |
| **0x4c / 0x50, 0x54** | ref, len | window shape region | 0x50 | |
| **0x58..0x64** | 4×f32 | **bounds x, y, w, h** (global, top-left origin) | 0x5c | frame |
| **0x68** | u32 | shape/bounds seed | 0x6c | |
| **0x6c** | u32 | **geometry seed**; bump on any change | 0x70 | |
| **0x70, 0x74** | u32 | tags (`CGXSetWindowListTags`) | 0x74 | 0 |
| **0x78** | u32 | last display sync seed | 0x7c | 0 |
| 0x80–0x90 | | dock rect (`_CGXSetDockRectWithReason`) | | 0 |
| **0x94** | u32 | **window color profile ID** (new) | | **0** |
| 0x98–0xb7 | | drag / filter state | | 0 |

### 4.3 Lock record (window.RW, 0x18 bytes)

Unchanged from 10.5 [V]:

| off | meaning |
|---|---|
| +0 | ShmemGuard |
| **+4** | condition; **must be 0** |
| **+8** | pending-flush seed (LE). The client increments it in `__CGSFlushWindowRegion` and loops `Sync(3)` while it is non-zero. |
| +0xc | dirty acknowledgement |

### 4.4 Other per-window routines (ids that matter)

All are answered with a 36-byte RetCode 0 reply unless noted.

| id | routine | request layout |
|---|---|---|
| 29207 | TerminateWindowList | 32 n, 36.. wids |
| 29208 | MoveWindow | 32 wid, 36 dx, 40 dy (int32 deltas, `cvttss2si`) |
| 29210 | OrderWindow | 32 wid, 36 place (1 above, −1 below, 0 out), 40 relativeTo |
| 29211 | OrderWindowList | 32 n1, wids[n1], n2, places[n2], n3, rel[n3] (hand-verified with n=3) |
| 29212 | SetWindowLevel | 32 wid, 36 level |
| 29213 | GetWindowLevel | reply 40, level @36 |
| 29223 | SetWindowType | 32 wid, 36 type |
| 29251 | SetWindowProperty | 32 wid, 36 string `{off, cnt, bytes}` key, then string value |
| 29254 | SetWindowEventMask | 32 wid, 36 mask |
| 29260 | SetWindowShape | OOL region @28 (16 bytes), NDR @44, 52 wid, 56 a2 (int), 60 nInts |
| 29261 | SetWindowShapeInline | 32 wid, 36 a2, 40 nInts, 44.. ints |
| **29543** | ShapeWindow | 4 OOL regions @28/44/60/76, NDR @92, 100 wid, 104 a2, 108/112/116/120 counts (was 29540) |
| **29544** | ShapeWindowInline | 32 wid, 36 a2, 40 n, 44 ints[n] (four regions packed), then `len1, off2, len2, off3, len3, off4, len4` in ints: the shape at 0, the **opaque shape** third (was 29541); see §11 |
| 29263 | CreateWindowAlphaPlane | 32 wid. Set info +0x12, then the backing gets an alpha plane. |
| 29415 | OrderFrontConditionally | 32 psn.hi, 36 psn.lo, **40 wid**, 44 / 48 high / low halves of the 64-bit third argument (still "window is the third word") |
| 29394 | SetWindowRegion | OOL region @28, NDR @44, **52 wid**, 56 string `{off, cnt}` + bytes (name), then nInts |
| **29586** | SetWindowRegionInline | **new**: 32 wid, 36 name string `{off, cnt, bytes…}`, then nInts, ints |
| 29396 | DeleteWindowRegion | 32 wid, 36 name string |
| 29433 | DragWindowRelativeToMouse | |
| 29435–29437 | movement groups | |

**Region names** (CFStrings in CG) [V]:
* `kCGSDragRegion` = **"kPkgDragRegion"**
* `kCGSButtonRegion` = "kPkgButtonRegion"
* `kCGSActivationRegion` = "kPkgActivationRegion"
* `kCGSSpecialCommandRegion` = "kCGSSpecialCommandRegion"

AppKit calls `CGSAddDragRegion` and similar functions, which send 29394 or 29586 (inline when small) and
29396.

## 5. Drawing: backing store

### 5.1 `GetWindowBackingInfo` 29283

* Request: wid @32.
* Reply (52 bytes): backingRef @36, guardRef @44.
* Unchanged. [V]

### 5.2 Backing info record (window.backing.RO, 0x38 bytes)

Filled by `CGXBackingStoreCreate` [S]; client verified in unicorn [V]. **Identical to 10.5.**

| off | meaning | fake |
|---|---|---|
| 0x00 | display sync seed at last flush | 0 |
| 0x04 | backing seed (bump on resize) | 1 |
| 0x08 / 0x0c | width / height | w, h |
| **0x10** | pixel shmem id (mapped RW, "MapShmem(id, 2)") | id |
| 0x14 | alpha-plane shmem id | 0 |
| **0x18** | rowbytes = `(bytesPerPixel*w + 63) & ~63` | |
| 0x1c | alpha rowbytes | 0 |
| 0x24 | accelerated surface | **0** |
| 0x30 / 0x31 / 0x32 / 0x33 | compressed / tall (h > 0x800) / purged / … | 0 |
| 0x34 | acceleratable | **0** |
| 0x35 | accelerated | **0** |

The **guard** (window.backing.RW, 0x14 bytes) is unchanged: +0 guard count (the client holds it; observed
0x01000000 while locked); byte +0x10 is set to 1 by the client to mean "modified".

### 5.3 Pixel format

`RIPDeviceCreateWindowDevice` (libRIP) maps the depth code (info +0x1c) to a blt encoding [S]:

| depth | encoding | memory bytes |
|---|---|---|
| **0x1004** | `--------rrrrrrrrggggggggbbbbbbbb` (32-bit little-endian xRGB) | **B, G, R, x**. What the real Intel server gives native clients (`CGXNewWindow`: depth \| 0x1000 unless connection flag 0x40). |
| 4 | `--------RRRRRRRRGGGGGGGGBBBBBBBB` (big-endian) | x, R, G, B (the 10.5 PPC format) |
| 1 | W8 | |
| 2 | P8 | |
| 3 / 0x1003 | RGB555 BE / LE | |
| 5 / 0x1005 | RGB 16 bits per sample | |
| 6 / 0x1006 | float RGB | |

Any other depth fails the context creation.

**With an alpha plane** (info +0x12 = 1), drawing is premultiplied ARGB in the same word order, so the
alpha byte is memory byte 3 for 0x1004. [I] In practice AppKit draws premultiplied ARGB into every
window, with or without an alpha plane; the opaque shape decides where the server uses it (§11). [V]

### 5.4 Lock path, verified (`win/t_lock.py` runs the real `__CGSLockWindow` / `__CGSUnlockWindow`)

`CGSDeviceLock` calls `__CGSLockWindow(cid, win, 0x14)`; 0x14 is the plain bitmap path, 0x12 the
accelerated one. On the first lock:
1. GetWindowBackingInfo.
2. Resolve backing.RO and backing.RW.
3. **MapShmem(pixels, 2)**.
4. Resolve the visible, dirty and shape regions from the info refs, then read the bounds from info +0x58.
5. **Sync(wid, 3, 0)**. This is sent while lock+8 ≠ 0, or once when `backing+0 >= DisplaySynchronizeSeed`
   (display table header +0x0C; 0 if no table).
   * With the table seed at 1 and backing+0 at 0, **no Sync is sent** (verified).

Later locks re-read nothing while the seeds are unchanged. Unlock sends nothing.

`SynchronizeWindowBackingStore` 29285 is unchanged: wid @32, mode @36, seed @40. **Zero lock+8 and reply
0.**

`SetWindowType` 29223 is sent only for nonretained windows, or when `sCGSEnableRetainedWindows` is set.

`CGSDeviceLock` only tries the accelerator (QuartzGL, `cglsInitialize`) when libRIP passes flag 1 (QuartzGL
enabled) and win+0x1a8 ≤ 1. A default NSWindow takes the plain path. [S for CG; I for the default
QuartzGL being off]

## 6. Flushing (unchanged ids) [V layout; S logic]

`__CGSFlushWindowRegion` increments **lock+8** (`CGSShmemSeedIncrement`) and sends one of these
simpleroutines (no reply):

| id | routine | request |
|---|---|---|
| **29279** | FlushRegionInline | bits 0x13; NDR @24, **wid @32, nInts @36, ints @40..** (used while region bytes ≤ 0x3fff) |
| 29280 | FlushRegion | bits 0x80000013, size **60**; OOL region @28 (16 bytes), NDR @44, **wid @52, nInts @56** |
| 29281 | FlushWindowList | |

* The region is window-local, top-left origin, in backing pixels, as **LE** int32.
* The server blits those rects and does `lock+8 -= 1`.
* Surfaces (`FlushSurfaceInline` 29298, `FlushSurface` 29299) are used only by `NSOpenGLContext` /
  layer-backed GL views.

## 7. Events

### 7.1 Delivery (unchanged mechanism) [S]

1. The server appends datagrams to the connection stream and sets conn-shmem word 0 (LE) to the pending
   bytes.
2. It sends **EventPing 29201**: a header-only simpleroutine (bits 0x13, size 24) to the event port.
3. The client's `_snarfEvents` loops up to 10 times while word 0 ≠ 0:
   * if word 0 ≤ 0x4000: **GetPortStreamInline 29330**.
     * Request: header only (24 bytes).
     * Reply: RetCode @32, **u32 n @36, n bytes @40**, size `40 + round4(n)`.
   * otherwise: **GetPortStreamOutofline 29331**.
     * Reply 56 bytes, complex: OOL @28 (16 bytes), NDR @44, u32 n @52.
4. The client calls `CGSDispatchDatagramsFromStreamWithData`.

**Datagram:** `{u32 LE type ≤ 3, u32 LE length, payload}`, with no padding. Type 0 is an event.

### 7.2 CGEvent payload: still **big-endian** on x86_64 [V]

The real 10.6 x86_64 `CGEventCreateFromDataAndSource` was run on three of the worked datagrams from the 10.5
document (left mouse down, key down 'a', app-activated) **byte for byte**. It decodes:

| example | decoded |
|---|---|
| left mouse down | type 1, location (100, 100), timestamp 1e9 ns, flags 0x100, window 42, click 1, pressure 255, window-under-mouse 42, window height 300, display height 768 |
| key down 'a' | keycode 0, keyboard type 40 |
| app activated | type 13, subtype 1 |

The decoder `bswap`s:
* the version word;
* every descriptor word;
* every u16 and u32;
* 8-byte values, sent as low word then high word, each BE.

**The 10.5 encoder can be reused unchanged.** Field ids and ordering rules are unchanged; field 55 (type)
still comes first. The real encoder `CGEventCreateData` also emits BE (see `ev/t_ev.py` output).

The client-side record is now 0xf0 bytes (version 3, length 0xf0):

| off | field |
|---|---|
| +8 | type |
| +0x10 / +0x18 | doubles: global location |
| +0x20 / +0x28 | doubles: window location |
| +0x30 | u64 timestamp |
| +0x38 | flags |
| +0x3c | window |

This record is internal only.

The decoder may also call `IOHIDEventCreateWithData` for an embedded HID event field. Do not send that
field.

### 7.3 Process and focus routines

The CPS routines keep their ids (29339–29393), except:

| routine | 10.5 id | 10.6 id |
|---|---|---|
| CheckInApplication | 29551 | 29554 |
| GetConnectionPSN | 29520 | **29523** |
| GetDockRectWithReason | 29553 | **29556** |

`SetFrontProcess` 29342 request: 32 PSN `{hi, lo}` passed by value (8 bytes), 40 a2, 44 a3 (options). [S]

## 8. Other routines a fake server meets

| id | routine | answer |
|---|---|---|
| 29004 | SessionDeathWatchPort | **reply 40 bytes**: header, count = 1, port descriptor @28, **no NDR**. Give a port that dies with the session. |
| **29472** | CacheCreate (shared font cache, `CGSSharedFontCache`) | **Reply RetCode 1000.** `CGSCacheCreate` then makes its own area with `CGSCreateShmemWithTag`, which sends **CreateShmem 29828**. If that also fails, it falls back to a local malloc'd area (`_CGSCacheCreateArea`). [S] So either answer 29828 properly (request: task port descriptor @28, NDR @40, then size/options/… @48..@64; reply 48 bytes: RetCode @32, **u64 address @36** (the server maps it into the task), **u32 shmem id @44**) or error it too. |
| 29473 / 29474 | CacheMergeData / CacheMergeShmem | |
| 29822 | GetDebugOptions | **0** |
| 29908–29913 | color profiles: ColorProfileClient, Acquire, Register, Resolve, Release (simple), Reserved | **New in 10.6.** Triggered by `CGSSetWindowColorSpace` / `CGSCopyDisplayColorSpace` with non-zero profile ids. Keep display +0x13C and window +0x94 at 0, and answer errors to Register/Acquire. [I that AppKit tolerates the errors] |
| 29253, 29310, 29430, 29820, … | Get…Property, GetLoginName | variable inline replies (`size 0x30 + round4(n)`, n ≤ 0x400); a zeroed fixed-size template is **rejected**. **Reply RetCode 1000.** |

## 9. Is a plain NSWindow still on the backing-store path in 10.6? [S for CG/AppKit call sites; I overall]

**Yes.** `_NSCreateWindowWithOpaqueShape2` → `CGSNewWindowWithOpaqueShape`. With the default backing
location, acceleration hint 0, the drawing context comes from `RIPDeviceCreateWindowDevice` →
`CGSDeviceCreate` / `CGSDeviceLock` → `__CGSLockWindow(…, 0x14)`.

That is the same shmem bitmap path as 10.5, as long as backing info +0x24, +0x34 and +0x35 are 0.

Core Animation / OpenGL use **surfaces** instead: CGSAddSurface 29292, BindSurface 29295, FlushSurface
29298/29299, OrderSurface, SetSurfaceBounds. AppKit uses them only for `NSOpenGLContext` and layer-backed
views with GL content. TextEdit is not layer-backed. **Not run** — an emulated TextEdit should be watched
for 29292.

No new routine is *required* before a window appears, apart from the CreateWindowInline/CreateWindow
change and GetDebugOptions. The full list of MIG routines reachable from every CGS function AppKit imports
(call-graph depth 4) is in `appkit_mig.txt`. Every id there must at least get a correctly sized reply;
`cgs_routines.py` provides the sizes.

## 10. Minimal sequence

Ports: **B** = bootstrap service port, **C** = connection port, **E** = client event port. "ref" means
`{u32 id, u32 off}`. All values are LE except the event payload.

1. `bootstrap_look_up("com.apple.windowserver.session")` → **B**.
2. → B: **29000** ⇒ 64-byte complex reply `{port B @28, NDR, 545 @48, 0 @52, 'i386' @56, 1 @60}`.
3. → B: **29801** `{E, pid, name}` ⇒ 60-byte complex reply `{port C @28, NDR, cid @48, connShmemRef @52}`.
4. → B: **29831** MapShmem(task, id, mode) ⇒ `{RetCode 0, u64 addr @36, size @44, 0 @48}`. This happens
   once per shmem id: the connection shmem (RO), the scoreboard, the display lock (RW), the display table,
   the window info / lock, the backing info / guard and the pixels.
5. → C: **29428** SetConnectionProperty ×0..3; **29483** SetPrimaryConnection ⇒ RetCode 0.
6. → B: **29833** GetEventShmem ⇒ scoreboard ref (zeroed page, +0x3B4 = 1). Then **29835**
   GetDisplayShmem ⇒ lock ref (16 zero bytes), table ref, 0. Then **29810** MapFramebuffer, and **29807**,
   **29812**, … as queried.
7. → C: **29822** GetDebugOptions ⇒ 0.
8. → C: **29588** CreateWindowInline `{type, shape, opaque, options, tags}` ⇒ 56-byte reply
   `{RetCode 0, infoRef @36, lockRef @44, wid @52}`.
   * Create the info record (0xb8 bytes, §4.2, depth 0x1004, regions LE) and the lock record (zero) now.
9. → C: SetWindowLevel 29212, SetWindowEventMask 29254, properties 29251, shape 29261 / 29544,
   regions 29586 / 29394, tags 29250, alpha 29247, OrderWindow 29210 / OrderWindowList 29211 /
   OrderFrontConditionally 29415 ⇒ RetCode 0.
   * Track order (info +0x0c), level (+0x14) and shape (bounds +0x58, shape region, seeds +0x38 / +0x68 /
     +0x6c).
10. Drawing:
    * → C: **29283** GetWindowBackingInfo ⇒ `{backingRef, guardRef}`.
    * → B: MapShmem(pixels, 2).
    * → C: **29285** Sync(wid, 3, x) ⇒ zero lock+8, RetCode 0. To avoid this, put DisplaySynchronizeSeed =
      1 in the table header.
    * The client draws **B, G, R, x** bytes at `base + y*rowbytes + 4x`.
11. Flush: → C: **29279** FlushRegionInline(wid, n, LE ints). No reply. Blit, then `lock+8 -= 1`.
12. Events:
    * Append `{u32 0, u32 len}` + **BE** CGEvent payload to the stream.
    * Set `connShmem[0]` to the pending bytes.
    * Send **29201** (24-byte header) to E.
    * The client sends → C: **29330** ⇒ `{RetCode 0, n @36, data @40}`. The server lowers `connShmem[0]`.
    * Send an app-activated event (type 13, subtype 1) after the first window is ordered in, as in 10.5.

**Generic fallback.** Look up `CGS_ROUTINES[id]['reply']`:
* non-complex: header + NDR (`00 00 00 00 01 00 00 00`) + RetCode 0 + zeroed outs, to `size`;
* complex: header + count + descriptors, then NDR only if `size` leaves room for inline fields;
* `var` replies and routines returning OOL data or ports the caller needs: a 36-byte RetCode 1000 error.

## 11. Open questions / unverified

* AppKit's real behaviour was not emulated: whether TextEdit touches surfaces or color-profile routines,
  and whether it tolerates errors there. Log ids 29292–29311 and 29908–29913.
* The meaning of NewConnectionPort flagA/flagB, CreateWindow options bits other than AppKit's, and
  SetWindowShape `a2`.
* The exact order of MoveWindow dx/dy (taken as 36 = x, 40 = y, by analogy with 10.5).
* Mode-description contents were not re-run in unicorn: same size (200 bytes), offsets assumed unchanged.
* 29532 CopyWindowBackingStore, 29579 HWCaptureWindowList and 29899 SharedStorageCreate failed in the
  harness (polymorphic OOL).
* Connection shmem fields other than word 0.

## Files (in `notes10.6/`)

| file | contents |
|---|---|
| `cgs-protocol-10.6.md` | this document |
| `cgs_routines.py` | msgh_id → `{name, simple, req_size_test, req_complex, reply{size, complex, descs[(off, port/ool/oolports)], outs[(off, argIndex, nbytes)], desc_outs, var}, note}`. Offsets are absolute in the Mach message; argument 0 is the destination port. |
| `subsys.txt` | all 509 ids → server stub, argc, max reply |
| `id_map_10.5_to_10.6.txt` | the 222 names whose id changed, or that were added or removed |
| `layouts.txt` / `layouts.json` | per-routine request and reply word dumps with tags. `aN` is a scalar argument, `aN[k]` word k of a pointer argument, `aN*4` a size, `xmmN(float/double)` a float argument, `OUT(implarg j)` a server out-argument, `<desc …>` a descriptor start. |
| `h64.py` | standalone x86_64 unicorn harness: loads a Mach-O at a slide with rebase / bind / lazy-bind, imports become Python stubs, and internal functions can be hooked |
| `ana64.py` | client↔server stub extractor (`ana64.py ALL` or `ana64.py Name …`) |
| `manual.py` | the same extractor with explicit small values for counts |
| `gen_templates.py`, `t_templates.py` | generate `cgs_routines.py`; check that the templates are accepted by the client stubs |
| `win/t_lock.py` | real `__CGSLockWindow` / `__CGSUnlockWindow` against hand-built 10.6 records (args: depth, display sync seed) |
| `ev/t_ev.py` | real `CGEventCreateFromDataAndSource` / `CGEventCreateData` on the worked datagrams |
| `appkit_imports.txt`, `hitoolbox_imports.txt`, `appkit_mig.txt` | CGS imports, and the MIG ids reachable from each AppKit import |
| `cg_x64.s`, `cg_x64.nm`, `rip_x64.s`, `fn.py`, `cg_calls.py`, `infowr.py`, `sbuse.py` | disassembly and helper scripts. `fn.py NAME` prints a function; `cg_calls.py ROOT DEPTH` lists the reachable `__CGS*` stubs; `infowr.py 0xe0` lists the store offsets through a struct field. |

## 11. Learned while running Champagne (2026-10-20)

**Scrolling moves pixels on the server.** NSClipView scrolls with
`ScrollWindowRegionInline` 29499, a simpleroutine:
`wid @0, n @4, region[n] @8, m, region2[m], dx, dy, flags` (argument offsets
after NDR). Every pixel of `region` (window-local, top-left origin) moves by
(dx, dy) inside the backing store; AppKit then redraws only what was exposed.
`region2` was empty in every capture. Ignoring the routine leaves stale
pixels behind (a garbled scroll view). [V, Font Book]

**Tracking areas are server-side.** The server sends mouse-entered (8) and
-exited (9) events when the pointer crosses them; button rollovers (the
traffic lights) and NSTrackingArea depend on it. MIG packs the 64-bit
values on 4-byte boundaries:

| routine | arguments after NDR |
|---|---|
| AddTrackingAreaInline 29576 | `wid, n, region[n], u64 id, u32 options, u64 userData` |
| RemoveTrackingArea 29401 | `wid, u64 id` |
| RemoveAllTrackingAreas 29403 | `wid` |
| SetTrackingAreaEnabled 29404 | `wid, u64 id, u32 enabled` |
| SetTrackingAreaOption 29521 | `wid, u64 id, u32 option, u32 value` |

Entered/exited events carry field 60 (event number, 16-bit), 63 (tracking
number: the id's low 32 bits), 61 (the 64-bit id) and 62 (the 64-bit
userData). 64-bit fields use code 0: a low word, then a high word, each
big-endian. Found by encoding records with marker words through the real
`CGEventCreateWithEventRecord` + `CGEventCreateData`
(`tools/research/cgs/ev/t_track.py`); the id/userData assignment was
confirmed by the traffic lights' rollover. [V]

**Scroll wheel events (22)** carry 11/12 (line deltas, vertical/horizontal,
16-bit), 93/94 (16.16 fixed-point deltas), 96/97 (pixel deltas) and 88
(continuous: a trackpad). (`tools/research/cgs/ev/t_wheel.py`) [V]

**Resizing.** AppKit brackets a live resize with `DisableUpdateForConnections`
29243 and `ReenableUpdateForConnections` 29244 (`n, cids[n]`). The server
must show nothing in between and then present the new geometry and pixels
together; otherwise the screen shows the new size with old pixels, then the
new pixels (flicker). The real server re-enables by itself after a timeout;
Champagne uses one second. During the first resize AppKit also sends
`CreateWindowAlphaPlane` 29263, which gives the window a new backing: that
backing must keep the old pixels, because AppKit redraws only what it
believes changed. [V, TextEdit]

**Window alpha and the opaque shape.** AppKit draws premultiplied ARGB into
every backing store (the alpha byte is real even before
`CreateWindowAlphaPlane`: Font Book's title-bar corner pixel is `302a2a2a`).
The server uses that alpha outside the window's **opaque shape** and treats
the opaque shape as opaque. A titled window's opaque shape is its rectangle
minus 4×4 corners (only the top two for TextEdit, all four for textured
windows like Font Book's), so the rounded corners are transparent; menus,
the menu bar and the Help menu's guide arrow have an empty opaque shape, so
their alpha counts everywhere (the menu bar is translucent). The opaque shape
comes with `CreateWindow` (window-local) and is replaced by `ShapeWindow`
29543 (third OOL region) or `ShapeWindowInline` 29544 (region 3 of the packed
ints). Showing the corners opaque gives a dark wedge in each. [V, Font Book,
TextEdit]

**Shadows are the server's.** The client describes each window's shadow;
the server draws it from the window's shape:

| routine | arguments after NDR |
|---|---|
| SetWindowShadowParameters 29230 | `wid, f32 std, f32 density, i32 dx, i32 dy, flags` |
| SetWindowShadowParametersWithStretch 29562 | the same, then three stretch values |
| SetWindowListAlpha 29247 | `n, wids[n], f32 alpha, f32 duration` |

Seen with Font Book: the key document window 20 / 0.49 / (0, 15), menus
10 / 0.44 / (0, 10), and 0 for the menu bar and the guide arrow (no
shadow). `dy` is downward (top-left origin). [V]


**Processes (CPS).** The 10.6 server keeps the process table, by process
serial number (LaunchServices assigns them; job labels carry them, e.g.
`[0x0-0x1001].com.apple.TextEdit`). PSNs travel as `{hi, lo}` word pairs:

| routine | arguments after NDR | reply |
|---|---|---|
| SetNotifications 29343 | `psn, mask, ...`: the caller's own PSN | |
| SetFrontProcess 29342 | `psn, options` (1: front window only) | |
| GetFrontProcess 29341 | | `psn, 0, 0` |
| GetConnectionPSN 29523 | `cid` | `psn, 0, 0` |
| GetWindowOwnerPSN 29371 | `wid` | `psn, 0, 0` |

Activation is an AppKit-defined event (type 13): subtype 1 activated, 2
deactivated; the previous front application must get the second, or it keeps
drawing itself active. Applications don't reorder their windows when
activated: the server brings the process's menu bar forward (and, unless
"front window only", all its windows), and shows only the front
application's menu bar (level 24); the others stay ordered in but hidden. A
click in a background application's window activates it. When a client
exits, the server removes its windows and activates the owner of the
frontmost remaining one. [V, TextEdit + Calculator, Finder]

**Server-side dragging.** A press in a window's `kPkgDragRegion` (and not
in its `kPkgButtonRegion`) makes the server move the window. HIToolbox sets
drag regions on the menu bar (all of it) and on menus (the Help menu's
search header) too, which the real server never moves. Champagne drags only
windows below the main menu level (24); the tag bits that may mark windows
as immovable are not decoded yet. [V, Font Book]
