# Layer-backed views (Calculator's grey content)

Status: layer-backed views need OpenGL, which Champagne doesn't provide
yet. A stopgap override (below) makes them draw as ordinary views, so
Calculator works.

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
2. **IOKit framebuffer services.** The IOKit service exists now
   (`src/services/iokit`, a registry without drivers). It needs a framebuffer
   service per display (`ServiceForDisplayNumber`), the properties
   `CVDisplayLink` reads, and display notifications. coreservicesd's "could
   not get iokit object for disk0s2" wants a disk in the registry too.
3. **OpenGL through the guest's own software renderer.** 10.6 ships Apple's
   software OpenGL renderer (`OpenGL.framework/Resources/GLRendererFloat.bundle`,
   driven by `GLEngine.bundle`). CGL must be able to choose it when no
   accelerator exists, and its drawable must reach the surface from step 1.
   This is the large piece, and OpenGL apps (Chess) need it anyway.

## The stopgap (implemented)

The `hle` override `appkit-no-layer-backing` (src/hle/hle.cpp) makes AppKit
10.6.7 treat layer-backed views as ordinary ones: they draw into the window
backing like every other view, losing only Core Animation effects. A view
becomes layer-backed two ways, and both are patched:

| Site | Original | Patched |
|---|---|---|
| `-[NSView setWantsLayer:]+0x22`: keeps the `BOOL` argument in `ebx` | `mov ebx, edx` (`89 D3`) | `xor ebx, ebx` (`31 DB`) |
| `-[NSView initWithCoder:]+0x545`: the nib's "is a layer-tree host" flag in `r13b` | `setne r13b` (`41 0F 95 C5`) | `xor r13d, r13d; nop` (`45 31 ED 90`) |

The override applies only to AppKit with UUID
`204DDF4C-70DB-DBB2-77C1-5EFB10B52A5C`, checks both sites' bytes before
writing, and is switched off with `CHAMPAGNE_HLE=-appkit-no-layer-backing`
(or `CHAMPAGNE_HLE=off` for every override). It must be retired once
layer-backed views get the real path above.
