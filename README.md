# reframework-d2d-d3d12
An [REFramework](https://github.com/praydog/REFramework) plugin that adds a 2D drawing scripting API, the `d2d` API
of [cursey/reframework-d2d](https://github.com/cursey/reframework-d2d), drawn with its own D3D12 renderer instead of
Direct2D.

## How it differs from reframework-d2d
It's a drop-in replacement that also works under Proton on Linux. The `d2d` API is the same, so existing scripts don't need any changes. The file names are the same too (`reframework-d2d.dll`, `reframework-d2d.lua`), so installing it overwrites the original.

The original draws with Direct2D, which runs on top of D3D11On12, and that doesn't work reliably under Proton. This version turns shapes into anti-aliased triangles itself and draws them with D3D12, directly into the game's frame. Text is still laid out by DirectWrite, so font matching, fallback and kerning are the same, and the glyphs are drawn from a cache. If DirectWrite's own fallback finds no font for a character, the plugin uses an installed font that has it. Under Proton this is what makes emoji show up, since Wine's fallback only looks for fonts that Proton doesn't ship.

Scripts and drawing no longer wait on each other, and new images or text never make the game's GPU queue wait. Using the API wrong, like drawing outside a draw function, passing `nil` fonts, images or text, or passing text that isn't valid UTF-8, raises a Lua error instead of crashing the game.

## HDR
The plugin draws into the game's own back buffer, so it has to write whatever color space that back buffer is in. It reads the swap chain's format and writes sRGB, scRGB or HDR10 accordingly:

- `R16G16B16A16_FLOAT` is treated as scRGB: linear light, where 1.0 is 80 nits.
- `R10G10B10A2_UNORM` is treated as HDR10: PQ-encoded BT.2020, where 1.0 is 10000 nits.
- Anything else is treated as gamma-encoded sRGB and drawn exactly as before.

Scripts don't change: colors are still `0xAARRGGBB` in sRGB, and the plugin converts them, along with the colors it takes from glyphs and images. A script's white is 203 nits in HDR10 (BT.2408's graphics white) and 80 in scRGB (that space's own white). Alpha is still premultiplied, and blending still happens in the back buffer's own encoding, as it did in sRGB before.

Two things about it are worth knowing:

- No version of DXGI can be asked which color space a swap chain is in, so the format decides: 10 bits per channel is taken for HDR10 when the swap chain supports it. A game that keeps its 10 bit back buffer while HDR is off, or that switches HDR without replacing its swap chain, can end up drawn the wrong way. `d2d.detail.set_hdr_mode("sdr")` or `("hdr10")` is the answer to both, and the plugin's menu has a drop-down for it.
- REFramework's own menu is drawn by REFramework, not by this plugin, so it stays as it is.

The knobs are on the `d2d.detail` table and in the plugin's REFramework menu, saved to `reframework-d2d.json`:

```lua
d2d.detail.get_hdr()          -- { mode = "HDR10", detected = "HDR10", format = "R10G10B10A2_UNORM", white_nits = 203, ... }
d2d.detail.set_hdr_mode("auto")    -- "auto", "sdr", "scrgb" or "hdr10"
d2d.detail.set_hdr_white(203)      -- what a script's white is worth, in nits
```

## Installing
Copy `reframework-d2d.dll` to `<gamedir>\reframework\plugins` and `scripts\autorun\reframework-d2d.lua` to
`<gamedir>\reframework\autorun`.

## Building
Currently suggest building in RelWithDebInfo so that when issues arise you can debug and fix them.
```
git clone https://github.com/Samseys/reframework-d2d-d3d12.git
cd reframework-d2d-d3d12
cmake -B build
cmake --build build --config RelWithDebInfo
```

### Building on Linux
The plugin must use MSVC's ABI like REFramework (a MinGW build crashes when a Lua error is raised), so it's built
with clang-cl, lld-link and the LLVM tools against a copy of the MSVC headers and libraries:
```
cmake -B build-msvc -DCMAKE_TOOLCHAIN_FILE=cmake/clang-cl.cmake -DMSVC_SYSROOT=/path/to/msvc-sysroot -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-msvc
```
`MSVC_SYSROOT` holds `VC/Tools/MSVC/<version>/{include,lib/x64}` and
`Windows Kits/10/{Include,Lib}/<version>` (`ucrt`, `um`, `shared`, `winrt`), copied from a Visual Studio
install or downloaded with [msvc-wine](https://github.com/mstorsjo/msvc-wine). The headers spell file names with
inconsistent case, so on a case-sensitive file system the sysroot also needs lowercase aliases for them.

### Tests
The tessellator is plain C++ and has tests that build natively on any OS:
```
cmake -S tests -B build-tests
cmake --build build-tests
ctest --test-dir build-tests --output-on-failure
```

## Example
```lua
local font = nil
local image = nil

d2d.register(function()
    font = d2d.Font.new("Tahoma", 50)
    image = d2d.Image.new("test.png") -- Loads <gamedir>/reframework/images/test.png
end,
function()
    d2d.text(font, "Hello World!", 0, 0, 0xFFFFFFFF)
    d2d.text(font, "你好世界！", 0, 50, 0xFFFF0000) -- chinese
    d2d.text(font, "こんにちは世界！", 0, 100, 0xFF00FF00) -- japanese
    d2d.text(font, "안녕하세요, 세계입니다!", 0, 150, 0xFF0000FF) -- korean
    d2d.text(font, "Привет мир!", 0, 200, 0xFFFF00FF) -- russian
    d2d.text(font, "😁💕😒😘🤣😂😊🤔🥴👈👉🤦‍♀️", 0, 250, 0xFFFFFF00) -- emoji

    local str = "This is only a test"
    local w, h = font:measure(str)

    d2d.fill_rect(500, 100, w, h, 0xFFFFFFFF)
    d2d.text(font, str, 500, 100, 0xFF000000)
    d2d.outline_rect(500, 100, w, h, 5, 0xFF00FFFF)
    d2d.quad(100, 100, 500, 100, 500, 500, 400, 500, 5, 0xFF00FFFF)
    d2d.fill_quad(1100, 1100, 1500, 1100, 1500, 1500, 1400, 1500, 0xFF00FFFF)

    local screen_w, screen_h = d2d.surface_size()
    local img_w, img_h = image:size()

    -- Draw image at the bottom right corner of the screen in its default size.
    d2d.image(image, screen_w - img_w, screen_h - img_h) 

    -- Draw image at the bottom left corner of the screen but scaled to 50x50.
    d2d.image(image, 0, screen_h - 50, 50, 50)
    
    -- x, y, width, height, corner round x, corner round y, thickness, color
    d2d.rounded_rect(400, 500, 80, 40, 5, 15, 5, 0xFF00FFFF)
    -- x, y, width, height, corner round x, corner round y, color
    d2d.fill_rounded_rect(400, 500, 80, 40, 5, 15, 0xFF00FFFF)

    -- x, y, radius, color
    d2d.fill_circle(600, 500, 50, 0xFF00FFFF)
    -- x, y, radius x, radius y, color
    d2d.fill_oval(700, 500, 50, 80, 0xFF00FFFF)

    -- x, y, radius, thickness, color
    d2d.circle(800, 500, 50, 5, 0xFF00FFFF)
    -- x, y, radius x, radius y, thickness, color
    d2d.oval(900, 500, 50, 80, 5, 0xFF00FFFF)

    -- x, y, radius, start angle, sweep angle, color
    d2d.pie(1000, 500, 50, 0, 240, 0xFF00FFFF)
    d2d.pie(1100, 500, 50, 60, 240, 0xFF00FFFF)
    -- negative start angle equals +360 degree
    d2d.pie(1200, 100, 50, -90, 240, 0xFF00FFFF)
    d2d.pie(1200, 200, 50, 270, 240, 0xFF00FFFF)
    -- with clockwise=false
    d2d.pie(1300, 100, 50, -90, 240, 0xFF00FFFF, false)

    -- x, y, outer radius, inner radius, start angle, sweep angle, color
    d2d.ring(1200, 500, 50, 30, 0, 240, 0xFF00FFFF)
    d2d.ring(1300, 500, 50, 30, 60, 240, 0xFF00FFFF)
    -- negative start angle equals +360 degree
    d2d.ring(1600, 100, 50, 30, -90, 240, 0xFF00FFFF)
    d2d.ring(1600, 200, 50, 30, 270, 240, 0xFF00FFFF)
    -- with clockwise=false
    d2d.ring(1700, 100, 50, 30, -90, 240, 0xFF00FFFF, false)
end)
```

## API

### `d2d.register(init_fn, draw_fn)`
Registers your script with d2d allowing you to create d2d resources and draw using them.

#### Params
* `init_fn` a function that gets called when your script should create d2d resources (such as fonts via `d2d.create_font`)
* `draw_fn` a function that gets called when your script should draw using d2d and the d2d resources you've created in your `init_fn`

---

### `d2d.create_font(name, size, [bold], [italic])` **DEPRECATED**
**This function has been deprecated in favor of `d2d.Font.new(...)`**

Creates a font resource.

#### Params
* `name` the font family name
* `size` the size of the created font
* `bold` an optional boolean value to make the font bold
* `italic` and optional boolean value to make the font italic

#### Notes
You must call this function from the `init_fn` passed to `d2d.register`. That's the only valid place to call it.


---

### `d2d.text(font, text, x, y, color)`
Draws text on the screen at the position you supply using a font resource you've created.

#### Params
* `font` the font resource you've created in your `init_fn` via `d2d.Font.new(...)`
* `text` the text to draw
* `x` the horizontal position on the screen
* `y` the vertical position on the screen
* `color` the ARGB color of the text

---

### `d2d.measure_text(font, text)` **DEPRECATED**
**This function has been deprecated in favor of `d2d.Font:measure(...)`**

Returns the width and height of the rendered text

#### Params
* `font` the font resource you've created in your `init_fn` via `d2d.Font.new(...)`
* `text` the text to measure

---

### `d2d.fill_rect(x, y, w, h, color)`
Draws a filled in rectangle

#### Params
* `x` the horizontal position on the screen
* `y` the vertical position on the screen
* `w` the width of the rectangle
* `h` the height of the rectangle
* `color` the ARGB color of the rectangle

---

### `d2d.outline_rect(x, y, w, h, thickness, color)`
Draws the outline of a rectangle

#### Params
* `x` the horizontal position on the screen
* `y` the vertical position on the screen
* `w` the width of the rectangle
* `h` the height of the rectangle
* `thickness` the thickness of the outline
* `color` the ARGB color of the rectangle

---

### `d2d.rounded_rect(x, y, w, h, rX, rY, thickness, color)`
Draws the outline of a rounded rectangle

#### Params
* `x` the horizontal position on the screen
* `y` the vertical position on the screen
* `w` the width of the rectangle
* `h` the height of the rectangle
* `rX` the corner radius X
* `rY` the corner radius Y
* `thickness` the thickness of the outline
* `color` the ARGB color of the rectangle

---

### `d2d.fill_rounded_rect(x, y, w, h, rX, rY, color)`
Draws a filled in a rounded rectangle

#### Params
* `x` the horizontal position on the screen
* `y` the vertical position on the screen
* `w` the width of the rectangle
* `h` the height of the rectangle
* `rX` the corner radius X
* `rY` the corner radius Y
* `color` the ARGB color of the rectangle

---

### `d2d.quad(x1, y1, x2, y2, x3, y3, x4, y4, thickness, color)`
Draws the outline of a quad

#### Params
* `x1, y1` the first coordinate
* `x2, y2` the second coordinate
* `x3, y3` the third coordinate
* `x4, y4` the fourth coordinate
* `thickness` the thickness of the outline
* `color` the ARGB color of the quad

---

### `d2d.fill_quad(x1, y1, x2, y2, x3, y3, x4, y4, color)`
Draws a filled in a quad

#### Params
* `x1, y1` the first coordinate
* `x2, y2` the second coordinate
* `x3, y3` the third coordinate
* `x4, y4` the fourth coordinate
* `color` the ARGB color of the quad

---

### `d2d.line(x1, y1, x2, y2, thickness, color)`
Draws a line between two points

#### Params
* `x1` the first horizontal position on the screen
* `y1` the first vertical position on the screen
* `x2` the second horizontal position on the screen
* `y2` the second vertical position on the screen
* `thickness` the thickness of the line
* `color` the ARGB color of the rectangle

---

### `d2d.circle(x, y, r, thickness, color)`
Draws the outline of a circle

#### Params
* `x` the horizontal center on the screen
* `y` the vertical center on the screen
* `r` the radius of the circle
* `thickness` the thickness of the outline
* `color` the ARGB color of the circle

---

### `d2d.fill_circle(x, y, r, color)`
Draws a filled in a circle

#### Params
* `x` the horizontal center on the screen
* `y` the vertical center on the screen
* `r` the radius of the circle
* `color` the ARGB color of the circle

---

### `d2d.oval(x, y, rX, rY, thickness, color)`
Draws the outline of a oval

#### Params
* `x` the horizontal center on the screen
* `y` the vertical center on the screen
* `rX` the horizontal radius of the oval
* `rY` the vertical radius of the oval
* `thickness` the thickness of the outline
* `color` the ARGB color of the oval

---

### `d2d.fill_oval(x, y, rX, rY, color)`
Draws a filled in a oval

#### Params
* `x` the horizontal center on the screen
* `y` the vertical center on the screen
* `rX` the horizontal radius of the oval
* `rY` the vertical radius of the oval
* `color` the ARGB color of the oval

---

### `d2d.pie(x, y, r, startAngle, sweepAngle, color, clockwise)`
Draws a filled pie

#### Params
* `x` the horizontal center on the screen
* `y` the vertical center on the screen
* `startAngle` the pie start angle, range from -360 to 360.
* `sweepAngle` the pie sweep angle, range from 0 to 360.
* `color` the ARGB color of the pie
* `clockwise` by default is true, clockwise. Set false to counter clockwise.

---

### `d2d.ring(x, y, outerRadius, innerRadius, startAngle, sweepAngle, color, clockwise)`
Draws a filled ring

#### Params
* `x` the horizontal center on the screen
* `y` the vertical center on the screen
* `outerRadius` the ring outer radius
* `innerRadius` the ring inner radius
* `startAngle` the pie start angle, range from -360 to 360.
* `sweepAngle` the pie sweep angle, range from 0 to 360.
* `color` the ARGB color of the pie
* `clockwise` by default is true, clockwise. Set false to counter clockwise.

---

### `d2d.image(image, x, y, [w], [h])`
Draws an image at the specified position, optionally scaled.

#### Params
* `image` the image resource loaded in your `init_fn` via `d2d.Image.new(...)`
* `x` the horizontal position on the screen
* `y` the vertical position on the screen
* `w` the optional width to scale the image by
* `h` the optional height to scale the image by

#### Notes
If the `w` and `h` parameters are omitted, the image will be drawn at its natural size.

---

### `d2d.surface_size()`
Returns the width and height of the drawable surface. This is essentially the screen or window size of the game.

---

## Type: `d2d.Font`
Represents a d2d font resource.

---

### `d2d.Font.new(name, size, [bold], [italic])`
Creates a font resource.

#### Params
* `name` the font family name
* `size` the size of the created font
* `bold` an optional boolean value to make the font bold
* `italic` and optional boolean value to make the font italic

#### Notes
You must call this function from the `init_fn` passed to `d2d.register`. That's the only valid place to call it.

---

### `d2d.Font:measure(text)`
Returns the width and height of the rendered text.

#### Params
* `text` the text to measure

---

## Type: `d2d.Image`
Represents a d2d image resource.

---

### `d2d.Image.new(filepath)`
Loads an image resource from `<gamedir>\reframework\images\<filepath>`.

#### Params
* `filepath` A file path for the image to load

---

### `d2d.Image:size()`
Returns the width and height of the image in pixels.
