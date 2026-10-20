# Layer-backed views (Calculator's grey content)

Status: investigated 2026-10-20, not implemented. It needs OpenGL.

## What Calculator does

Calculator's content view is layer-backed (set in its nib). When the view
joins its window, AppKit sets up a layer-tree host:

```
-[NSWindow setContentView:] → -[NSView _setWindow:]
  → -[NSView(NSLayerKitGlue) _setUpLayerTreeRendererAndSurface]
  → -[NSView(NSLayerKitGlue) _setUpLayerTreeSurface] → -[NSSurface initWithView:]
```

When the window is ordered in, `-[NSSurface _createSurface]` asks the
WindowServer for a surface (`AddSurface` 29292). Today the generic reply
gives surface id 0, `CGSSetSurfaceBounds` fails with 1001, and the view
never draws: the frame shows, the content stays grey.

## What happens with real surfaces

An experiment that gave surfaces real ids (`AddSurface`, `ShapeSurfaceInline`
29301, `OrderSurface` 29297, `SetSurfaceOpacity` 29306 and `BindSurface`
29295 accepted, with `(wid, sid, …)` arguments after the connection port)
got further, then crashed. The experiment was reverted, because a crash is
worse than grey content. The sequence:

1. AppKit binds the surface, and `-[NSView _drawRectAsLayerTree:]` hands the
   layer tree to Core Animation's `CAView` (`_CAViewUpdate`).
2. `CAView` creates a `CVDisplayLink` for the display
   (`_CACGDisplayLinkRetain` → `CVDisplayLinkCreateWithCGDisplay`). That needs
   the display's IOKit framebuffer (the client calls `ServiceForDisplayNumber`
   29817, which we answer with no service). Initialisation fails, and
   CoreVideo's cleanup of the half-built link calls `CFMachPortInvalidate(NULL)`.
3. Past that, `CAView` renders the layer tree with OpenGL: QuartzCore imports
   `CGLChoosePixelFormat`, `CGLCreateContext`, `CGLSetSurface` (a CGL
   context drawing into a WindowServer surface) and `CGLFlushDrawable`.
   QuartzCore also has a software renderer (`CARenderSoftwareSetDestination`,
   used for `-[CALayer renderInContext:]`), but AppKit's layer-tree hosting
   doesn't use it.

## What a real fix needs

All of it stays guest-side or in Champagne's own services: no host graphics
frameworks.

1. **WindowServer surfaces.** Ids per window; bounds, order, opacity,
   bind, remove; and their pixels composited into the window (compositor,
   PNG sink, host windows). The request layouts are in
   `tools/research/cgs/layouts.json`. `FlushSurface` 29299 carries an
   out-of-line buffer, possibly how a software renderer presents.
2. **A minimal IOKit service.** Enough for a framebuffer service per display
   (`ServiceForDisplayNumber`), the properties `CVDisplayLink` reads, and
   display notifications. Other gaps want IOKit too: coreservicesd's "could
   not get iokit object for disk0s2", Dictionary's "IORegisterForSystemPower
   failed".
3. **OpenGL through the guest's own software renderer.** 10.6 ships Apple's
   software OpenGL renderer (`OpenGL.framework/Resources/GLRendererFloat.bundle`,
   driven by `GLEngine.bundle`). CGL must be able to choose it when no
   accelerator exists, and its drawable must reach the surface from step 1.
   This is the large piece, and OpenGL apps (Chess) need it anyway.

## A cheaper stopgap

An `hle` override (the guest-function override layer the architecture
plans, keyed by dylib UUID) could make AppKit treat layer-backed views as
ordinary ones: they would draw into the window backing like every other
view, losing only Core Animation effects. That's portable (it changes guest
behaviour, not the host), quick, and would make Calculator usable, but it
hides the missing OpenGL path rather than providing it.
