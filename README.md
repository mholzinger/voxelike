# voxelike32x

Rogue, as a 3D voxel world on the Sega 32X. The original game runs
untouched underneath; what you see is a dungeon of voxels and a camera that
circles the hero, pulls back, and tips over into a flat view and out again.

Status: playable, early. Rogue 5.4.4 runs unmodified behind the renderers,
with its messages, status, inventory, item prompts and tombstone on screen
and every common command reachable from the pad. The hero and all 26
monsters are voxel models that walk, hop, jab and fall apart; rooms stand at
different heights; the world takes turns on a clock while the player stands
still; and Start begins a new game after death.
There are sound effects but no music yet.
Not done: music, saving, high scores and naming items. Frame rates here are
from the ares emulator, not yet from hardware.

## Build

```
export MARSDEV=/path/to/marsdev/mars
make ENCOUNTER=2            # the release game with cinematic deaths
make ENCOUNTER=2 BESTIARY=1 # start in the unlocked Bestiary
make ENCOUNTER=1            # start in the Requiem showcase
make                        # game without cinematic deaths
make FLAT=1     # the flat view alone, without the 3D renderer
make STATS=1    # show frames a second and the time to draw one
make BENCH=7    # the same 256 frames every run, for timing (tools/mbench.sh)
make FULL_VIEW=1       # rays cross the whole map, not only the hero's room
make RENDER_TEST=7     # a bot plays dungeon 7 and times rooms, passages and fights
make FOLD_CHECK=1      # count cells the short screen fold-in missed (there should be none)
make POLY=             # rays draw everything, not polygons (POLY=1: polygons in flat colours; the default is 2, in the rays' bitmaps)
make edit              # paint the voxel models of models/ in the browser, in 3D, and save them back (tools/voxedit.py)
make POLYBENCH=1       # rom/polybench.32x: a room of flat polygons, timed (2: on one SH-2; 3: both draw; EYE=128..208; ACTORS=0..8)
make VERSION=0.1.0-alpha.1   # the name on the title screen; without it, dev- and the commit
make ARMOR=7 WEAPON=5   # dress the hero for looking at the art (Rogue's numbers)
make RES=0      # start in 160x112. RES=1 is 320x112 (default), RES=2 is 320x224
make shot       # build, run headless in ares, write shots/latest.png
make shot FRAMES=320 INPUT=keys.csv
make deploy     # scp to a MiSTer (MISTER=root@host)
make ship       # release what is on development: shows it, asks, pushes main
```

Run `make ship` from `development` to review the next release and
advance `main`. GitHub Actions builds the game, unlocked Bestiary
and Requiem showcase with the prebuilt Marsdev toolchain. The version
combines `VERSION` with the next tag number. Add notes in
`release-notes/<version>.md` or the workflow uses the commit log.
GitHub gets all three ROMs and their checksums. The itch.io channel gets
the regular game when publishing is configured. Development builds
are available as workflow artifacts.

`make shot` needs the headless ares fork (`ARES=` overrides its path). The
Makefile lists the rest: `PERSP=2` turns the camera by itself for measuring
and `BOT=1` builds a ROM that plays itself.

## Title screen

An amber `@` takes two steps through a chunky ASCII dungeon. The camera
tips toward the horizon, revealing the cubes that make up each glyph.
They gather into **Voxelike**, with the amber cubes finishing the V.
Start skips to the finished title during the animation. Press it again
to fly through the logo. In a 3D build, the camera dives toward the
generated spawn tile and the hero rises through it with his equipped
gear. BOT and BENCH builds open on the finished title and go straight
to gameplay.

`tools/bake_splash.py` uses the same font as the Mega Drive text layer to
build the animation into the ROM. The 32X draws it as 2x2 pixel blocks
with its own palette, then switches to the dungeon palette for play.

## How the flat renderer works

There are two renderers. This one draws the flat view, which the game shows
when the camera is tipped all the way over (and which is the whole game in
a `FLAT=1` build). The 3D one is described under "The 3D camera".

- The level is Rogue's own 80x24 curses screen, held as a character grid in
  RAM. `vox_load_screen` turns each character into terrain (an 8x8 footprint
  of voxel columns, up to 15 tall) or a creature standing on terrain.
- One voxel is 2x2 screen pixels. Horizontal doubling is a 16-bit write and
  vertical doubling comes from the 32X line table.
- The camera is a fixed oblique projection: voxel (x, y, z) lands on column
  `x - cam_x`, row `(y - z) - cam_y`. Each column is walked front to back and
  painted bottom to top, so every terrain pixel is written once.
- Because the camera never turns, a creature always lands on the same pixels.
  Creatures are baked into column sprites and stamped after the terrain, each
  clipped by whatever terrain stands in front of it.
- Rogue only knows cells. The renderer keeps a voxel position for every
  creature (told apart by Rogue's own monster pointer) and walks it to its
  cell with a small hop: 8 frames for a turn the player took, 24 for one the
  world took by itself. The camera follows the hero's in-between position.
- Each framebuffer keeps a rendered strip of the world: every row, and 312
  columns that slide along the framebuffer like a tape. Moving the camera is a
  line table rewrite plus the few columns that came into view. A change in the
  dungeon repaints only the rows of the columns through the changed cells.
- CRAM is `material * 8 + shade`. The hero's room is bright, what he can reach
  in a passage is bright, everything remembered is dim.
- A room's south wall is drawn two voxels tall so it cannot hide the floor
  behind it.

## Creatures

`models/creatures.txt` holds the hero and the 26 monsters as two ASCII
drawings each, a front view in material keys and a side silhouette; a voxel
exists where both agree. `models/materials.txt` is the palette.
`tools/bake_models.py` turns them into `sh_src/baked.h` at build time, and

```
tools/bake_models.py --preview shots/creatures.png
```

draws every creature with the renderer's projection, no ROM needed.

## What the hero wears and holds

In the 3D view the hero shows his armour and his weapon. `models/gear.txt`
holds a distinct body for each of Rogue's eight armours and a model for all
nine wieldable weapons, including an arrow, a dart and a shuriken. The port
tells the renderer what the hero has equipped, and `persp.c` adds the weapon
to the body wherever it stands
clear of it. A voxel column is solid from the ground up, so a weapon stands
on the floor by his right hand or has shadow under it. `make ARMOR=7
WEAPON=5` dresses him so whatever he owns, for looking at the art. The flat
view still shows him plain.

## Living heights

Rogue's map is flat. The renderer is not obliged to be:

- Every room stands on a brick plinth 2 to 4 voxels high, a different height
  from its neighbours (`rogue_ground` in `port/rogue_port.c` decides, from
  the room's number and the dungeon level). Passages run at ground level and
  step up halfway where they meet a door.
- The stairs' cell is sunk two voxels below its room, so the way down is a
  pit with steps into it.
- Rogue stops showing the floor of a dark room the moment the hero steps
  off it. The renderer keeps what was seen and draws it dimmer, so a dark
  room is explored and stays explored.

Creatures and falling pieces stand on whatever ground is under them. Both
renderers draw the plinths.

## The 3D camera

The game's main view is drawn by `sh_src/persp.c`: a camera with perspective
that circles the hero.

The default Fixed angle camera holds its heading while the hero walks. X
and Z turn it 90 degrees, and holding MODE zooms in. In either camera,
tap MODE to cycle resolution. Hold for 15 vblanks to start zooming.
Free orbit can swing
toward a clearer view when a wall hides the hero. A new direction press
pauses that swing, and manual camera turns hold off recovery for three seconds.

Up on the D-pad is the map direction nearest to away from the camera.
A new press uses the angle visible when it begins. A held direction
keeps its meaning through a swing, and one quick tap can queue during
a walking or attack animation.

| Pad in Free orbit | Camera |
|---|---|
| X, Z | swing left and right around the hero |
| Y, tapped | swing behind the hero, so up on the D-pad is the way he faces |
| Y, tapped twice | swing back to north |
| Y, held | tip the view over into the flat one, or back out of it |
| MODE, held | pull back to show more, until it is let go |
| MODE, tapped | next resolution: 160x112, 320x112, 320x224 |

The game starts in wide mode. Tap MODE on a six-button pad to move
from wide to fine, then coarse, then wide again. The current setting
appears above the status panel for a moment.

| Build | HUD | Polygon gameplay |
|---|---|---|
| `make RES=0` | 160×112 | Voxel edges rounded out to pairs of pixels |
| `make RES=1` (default) | 320×112 | Single-pixel voxel edges, paired texture samples |
| `make RES=2` | 320×224 | Single-pixel voxel edges and texture samples, 224 distinct rows |

The polygon framebuffer is always 320 pixels wide. The coarse label
describes the voxel and texture sampling grid. Both 112-row modes show
each row twice. The ray renderer has a separate compiled routine for
each resolution. Black uses palette index 1 because the 32X drops
zero byte writes to the framebuffer.

During play the rays only look at the room the hero is in and two cells
round it. In a passage or a dark room, that is two cells round the hero.
Everything outside is black. Dim surfaces more than five cells behind the
hero are drawn in one colour, not their texture. The title, the death
scene and the other cinematics still draw the whole map. `make FULL_VIEW=1`
builds the game without the room limit.

What lies outside the room is on a map in the top right corner, two pixels
to a cell, made from Rogue's own screen, which keeps what the hero has seen.
Walls, doors and passages are solid, floor is every other pixel so the
picture shows through, the stairs are green and the hero is a light dot. It
is drawn by the Mega Drive in tiles 256 to 375, a few tiles a frame as they
change, and gives way to a message.

`make RENDER_TEST=7 RES=1` measures it. A bot plays dungeon 7, and up to 32
frames each in rooms, passages and fights are drawn twice with the same
camera: once without the creatures, then with them. The yellow lines give
the mean of each in timer ticks, and the mean time to fold in Rogue's
screen after a step in a passage. In ares, which is quicker than the
hardware, at 320×112 (6,000 ticks is two vblanks):

| Mean ticks to draw | Rooms | Passages | Fights |
|--------------------|-------|----------|--------|
| Whole map (`FULL_VIEW=1`) | 7369 | 7987 | 9247 |
| Room limit (default)      | 6149 | 3382 | 6567 |

When Rogue's screen changes, only the cells whose answer can have changed
are worked out again: those whose character changed, those within two cells
of the hero before or after, and those of a lit room entered or left. The
rock beside passages is redone within two cells of a change, and the 3D
renderer copies only the box of changed cells. In ares this step went from
about 7,260 ticks to 2,600 in a passage. `make RENDER_TEST=7 FOLD_CHECK=1`
runs the whole-map pass after the short one and counts what it would still
change in `fold_missed`: zero over five levels.

The game draws the hero's room, passages and dark rooms as polygons
(`sh_src/poly.c`), with the rays' bitmaps on floors and the tops of walls;
the rays still draw scripted scenes such as the dungeon entrance. The
Bestiary uses the same polygon renderer as gameplay. `make POLY=` gives everything
back to the rays, and `make POLY=1` is the polygons in flat colours. A cell that is one height all over is a box, its top
and the sides that stand above their neighbours each one colour, with
floors in two shades cell and cell about (a floor is a slab one voxel
high, however far its plinth has lifted it; a wall is two). A door, stairs, a thing on the
floor and every creature is drawn as its voxel columns, each a small box
rounded to the selected pixel grid. Ground is painted first, then what
stands on it cell by cell, farthest from the eye first along each axis.
The secondary SH-2 clears the picture with the fill hardware while the
primary projects the corners of the cells; then each draws half the
screen. With `RENDER_TEST=7 RES=1` in ares a room takes about 2,050 ticks
where the rays take about 6,100, and a fight 2,070 where they take 6,550.
Blood stains are not drawn yet.

A textured software polygon renderer and a cached ground plane were also
tried and were no faster. They are not in this tree.

`make POLYBENCH=1` asks a narrower question: how fast is a room of
flat-coloured polygons? It builds `rom/polybench.32x`, which draws one room
of Rogue's largest size (22 by 9 cells, about 230 quads a frame) through
the game's camera at 320 by 112, with no textures. Quads are
sorted far to near in buckets and every span longer than two words is
painted by the 32X's fill hardware, on rows 512 bytes apart so that no fill
crosses a 256-word page. In ares it takes about 2,000 ticks a frame (2,200
at worst) against about 6,100 for the rays in a room. The secondary SH-2
does all the drawing and the primary waits for it most of the frame, so
the two are not yet sharing the work. Results are in `polybench_result`.

Creatures in it are not polygons. Each is drawn as its 64 voxel columns,
far corner to near, every column a box of whole words with its top in one
colour and its side coloured by height, placed by steps from one projected
point. `ACTORS=n` stands n of them in the room (5 unless given). One costs
about 170 ticks: the room takes about 2,000 ticks empty, 2,190 with the
hero alone and 2,820 with five.

`make POLYBENCH=3` shares the drawing: the primary draws the left half of
the screen and the secondary the right, each in the same far-to-near order.
The framebuffer takes no write while a fill is running, so neither can use
the fill hardware for spans when both draw; spans are written by the CPU
and only the clear is a fill. Five creatures then take about 2,180 ticks
(2,370 at worst). Writing spans by CPU with one SH-2 drawing (`SOFT=1`)
takes 3,380, so the fill hardware is worth about a sixth and the second
CPU more than that.

A wall cell's side is drawn only where the cell beside it is not wall.
Cells along a wall are about as far from the eye as each other, so depth
buckets cannot be relied on to paint a neighbour over a side that faces it;
drawn, those sides showed as dark slivers along the wall.

Every 48 frames one creature in it goes to pieces, as in a fight: forty of
its voxels fly out and fall while it is not drawn. The pieces are projected
one by one and written over the finished picture by the primary. The frame
costs the same with them as without (`SHATTER=0`): forty pieces take about
as long as the creature they came from.

Floor tiles and wall caps use 8×8 material maps in `models/terrain.txt`.
The maps adapt Kenney textures to the dungeon palette and run through
the same asset baker as the creature models. Both renderers
draw the same terrain geometry and textures.

The flat view is the fixed renderer itself, at its 60 frames a second.
Getting there is one continuous move: the focal length grows from 128 to
3072 with the eye going back and up to match, which takes the perspective
out of the picture until a voxel is one fat pixel wherever it stands. That
is the fixed view's projection, so the renderers swap and the picture does
not jump. Turning the camera from the flat view tips it back out first.

- It is a voxel-space renderer: one ray per screen column across the ground,
  nearest first. A cell that is one height all over (nothing, floor, wall) is
  settled in one step, a run of empty cells in one more, and only the rest
  are walked voxel by voxel.
- Both SH-2s draw: the primary the even columns, the secondary the odd ones,
  started through COMM6. The secondary purges its cache first, because it
  has not seen what the primary wrote to the world.
- The camera basis comes from SH2ZAM (`third_party/SH2ZAM`, MIT, a vendored
  subset). Each ray's two reciprocals come from the SH-2's own divider, and
  the columns' slopes from a table made when the focal length or resolution
  changes. Zooming by moving the eye reuses the slopes and scanline
  projection, and rebuilds depth entries only across the range rays can hit.
- Normal builds keep the picture on screen when the camera, terrain,
  creatures and particles are still. STATS and BENCH builds continue
  drawing frames for timing.
- Each cell's facts sit in one 16 byte record, a cache line, and a floor's
  colours in 64 bytes.
- Measured on a MiSTer with `tools/mbench.sh` (a fixed dungeon, the camera
  going once round it, 256 frames): a frame takes 4298 FRT ticks on average
  and 4894 at worst at 160x112, inside the 6000 that 30 frames a second
  allows.
- What was learned getting there, each step timed on the MiSTer:
  - It started at 6105. ares said 3307 for the same frames, so ares is for
    checking pictures and counting instructions, not for frame rates.
  - Writing to the framebuffer costs next to nothing, a third wide multiply
    in the floor's pixel loop cost nothing that showed, and keeping the
    depth tables in the cache gained 1.5 percent.
  - Splitting the ray routine so its common path is 1.4K and not 2.3K
    gained 2.8 percent.
  - Sending a ray was the cost nobody was looking at: the code that works
    out its direction ran from ROM, with a divide and two reciprocals done
    by subroutine. From RAM, with the hardware divider, the frame went from
    6105 to 4766.
  - The two SH-2s slow each other: one drawing its half alone took 5303
    where both together took 6105.
  - The cache's two "do not replace" bits (OD and ID in the SH-2's CCR)
    are no help set around a whole frame's rays. With data kept out the
    frame took 13653 where it takes 4765; with code kept out it did not
    finish in the time allowed.
  - The compiler's pixel loops had waste in them (a colour looked up
    twice, constants loaded every pixel) that went away when the loop was
    written as a run with the pixel in a variable: 4766 to 4529 at
    160x112, with no assembly.
  - The SH-2 shifts one place at a time, so the compiler shifts a signed
    number right by calling a routine, and that routine is in ROM. Two
    table lookups a cell did it. Shifting an unsigned number there, which
    is done in line, gained 4 to 5 percent.
  - `ares-headless --profile` and `tools/profile.py` found it. Measure
    first.
- Creatures are real voxel models here: `tools/bake_models.py --solid` turns
  the same two drawings into 8x8 columns of voxels, and the renderer stands
  them on the cells they are over, turned to face the way they last moved,
  mid-step and mid-hop included. A flash colours the whole model.
- Up on the D-pad is away from the camera: the pad's direction is turned by
  the camera's in quarter turns, and holds on to the one it has.
- The loose voxels of something that died are placed over the finished
  picture where the camera sees them.
- A creature's art may carry a back view (a third group of 8 per layer in
  `models/creatures.txt`); the hero has one. Without it the back half takes
  each layer's commonest material, so there is no face on the back.
- Limits: a creature is solid from the ground up (a gap between
  legs is shadow, and fliers stand on the floor), loose voxels show through
  walls for the moment they last, and far floor shimmers. The build uses
  225K of the 256K of RAM.

### Rival Lights rendering notes

The SH-2 disassembly notes and ares traces for both demos are on
`32x-builder`'s `wip/packed-span` branch. Read the study from any checkout
without switching branches. Its reproduction commands run from the
`32x-builder` root, where the demos live under `srcref/Rival_Lights_Demo*`.

```sh
git -C ~/src/32x-builder show 7f186fa:devdoc/RIVAL-LIGHTS-32X.md
```

[The solid span writer](sh_src/poly_span.h) uses the idea from
`0x06003180` in the regular demo. It handles odd edges with bytes, aligns
with a word and writes 16 pixels at a time with four longword stores.
The textured spans still sample the bitmap. Each SH-2 times its own draw
and the split moves in pairs of pixels. Rounding the old boundary down
made a one-pixel correction move two pixels left or none right.

[The polygon renderer](sh_src/poly.c) also reuses the top corner and
bottom row found while clipping each quad. Before either CPU walks an
8×8 voxel model, it projects the full horizontal extent from the same
steps it uses for individual columns. A model wholly across the split
costs that CPU no column visits.

#### What the experiments cost

In ares (NTSC-U, SH-2 recompiler, GCC 15.2), `make SNAP=2 POLY=2` and
`python3 tools/snapbench.py` timed 128 views at each of 12 stations.
The first column of times averages the 12 medians. Lower is faster.

| Build | Mean median ticks | Worst ticks |
|---|---:|---:|
| Before | 4216 | 6020 |
| Packed solid spans alone | 4225 | 6049 |
| Symmetric split alone | 4236 | 6071 |
| Symmetric split and shared quad bounds | 4167 | 6014 |
| All four changes | 4079 | 5967 |

The combined build improved all 12 medians. The maze went from 6020 to
5824 at worst. The maze edge rose from 5961 to 5967 and became the slowest
case. The margin under 6000 ticks is narrow and hardware timing is still
open. Static RAM ended at `0x0603dd90` in both SNAP builds.

With `make RENDER_TEST=7 RES=1`, the bot measured 32 pairs per scene.
Mean ticks with creatures went from 2410 to 2346 in rooms, 1896 to 1851
in passages and 2835 to 2791 in fights. The host check in
[tools/test_poly_span.c](tools/test_poly_span.c) covers every nonempty
span on a 320-pixel row and checks that exchanging the CPUs mirrors the
split.

For the picture check, compare by displayed flip and station. A faster
run reaches later passages earlier, and two flips can fall in one logged
refresh. With the timing line masked, 305 matched captures from the last
six stations agreed. In the first room 127 of 128 samples agreed. At
refresh 382 the composite PNG differed by 104 pixels even though the
displayed 32X bank matched byte for byte. The adjacent captures agreed
and both banks matched after refresh 383. The cause is unresolved.

#### Where pixels get painted twice

A separate trace of the original plain room recorded the row and
half-open x range of each solid, textured and voxel span before writing
it. Walking each frame's spans backwards with a bit per pixel counts
writes later covered by another span. These are 79 complete frames after
16 settling frames. The hardware clear and loose particles are excluded.

| Source | Pixels written | Later covered |
|---|---:|---:|
| Solid quads | 459,678 | 30.5% |
| Textured quads | 1,047,804 | 8.7% |
| Voxel columns | 452,626 | 65.9% |

Only 8,040 of 52,084 solid spans held an aligned 16-pixel block.
Later draws completely covered 43,917 of 91,922 voxel spans in this sample.
Rival Lights subtracts covered intervals from open ranges on each row.
Here the painter draws far to near, so skipping a later span just because
it overlaps an earlier one would hide the nearer surface. A trial needs
to preserve the visible order and the gaps between separate voxel stacks.

#### Floor and texture experiments

The next pass kept 320×112 and used the preceding optimized build as
the baseline. Each CPU now tests the projected footprint of a box
against its own columns before preparing the bitmap or walking its sides.
A long side beside a pit can use extra corners, so those runs keep the
full test. A corner behind the near plane can hide the top while leaving
a side visible.

Each CPU holds four shaded single tiles and four alternating pairs.
Single tiles wrap every eight texels by masking off the bit that selects
the second tile. The same mask applies to odd edge pixels in C and to
the SH-2 loop that paints pairs. A wall cap no longer evicts a pair of
floor tiles. The extra storage moves the SNAP build's RAM endpoint from
`0x0603dd90` to `0x0603e1d8` (+1,096 bytes).

| Experiment at 320×112 | Mean median ticks | Worst ticks |
|---|---:|---:|
| Before the floor pass | 4079 | 5967 |
| Cache projected texture steps by row and height | 4126 | 5983 |
| Eight entries per CPU with duplicate halves copied | 3936 | 5739 |
| Early horizontal rejection alone | 3867 | 5565 |
| Early rejection and separate caches, eight singles and four pairs | 3852 | 5633 |
| **Selected build, four singles and four pairs** | **3854** | **5617** |

These are separate trials. The row cache saved multiplies but lost
time overall, so the renderer still calculates steps for each span.
Four singles saved 1,088 bytes against eight and cost two ticks in
the mean of the medians. All 12 medians improved over the baseline.
The early rejection trial alone had the lowest worst case.

Separate counters across both CPUs in the east–west passage showed
about 134 texture requests and 21 misses per frame before, 86 requests
and 10 misses after. In dungeon 7 (`make RENDER_TEST=7 RES=1`), room,
passage and fight means fell from 2346, 1851 and 2791 ticks to 2215,
1752 and 2638. All timings here are from ares.

Temporary SNAP builds checked the 320 visible bytes of each of the
112 rows after both CPUs finished. All 96 checksums matched at eight
angles per station. A sanitized host comparison also matched all 128
texels of 20,000 tile requests against the previous expansion.

#### Voxel occlusion and creature rendering

The floor build drew 356,802 two-pixel words in the voxel column pass
over 128 plain-room views. Later draws **within the same model** covered
232,063 (65%). A front-to-back trial kept a bit per word on each row.
It lost time even with this much overlap. Of the 147,728 spans, 135,919
were just two or three words wide, leaving little work to save per test.

The game still paints far to near. [The model baker](tools/bake_models.py)
records each solid stack as a bottom and an exclusive top in one byte.
The hero gets the same table whenever equipment or an attack pose changes.
The renderer reads the first stack of each neighbour toward the eye to
find the hidden part of the side. A gap at the feet leaves that side
visible. Terrain without gaps needs just the two heights. The model's
facing sets the two strides once, and the walk steps the projected
position along with the model indices.

For creatures the far corner depends on the eye relative to the model
centre. Using the camera heading alone reversed the order on one side
of the screen. A rear column could then paint its shaded side over a
nearer top, leaving vertical stripes. To check this, face north with
an ice monster facing south, move it across the view and watch the
crown and eyes in all three modes.

| 320×112 in ares, 12 SNAP stations | Mean median ticks | Worst ticks |
|---|---:|---:|
| Floor build | 3854 | 5617 |
| Per-model coverage mask trial | 4148 | 6079 |
| Stepped walk, stack tables and terrain heights | 3783 | 5468 |
| Selected build with fixed-point camera multiplies | 3764 | 5490 |

The selected build improved all 12 medians against the floor build.
With `POLY_PROF=1`, the primary SH-2 spent 1309 ticks per frame on
creatures in the crowded room, down from 1487. The dungeon 7 bot
measured 2139 ticks in rooms, 1669 in passages and 2556 in fights.
Static RAM grew by 616 bytes and the padded SNAP ROM by 16 KiB.
Hardware timings remain open.

All 96 sampled SNAP framebuffer checksums matched the floor build.
[The host test](tools/test_poly_columns.c) checks every 15-level
occupancy pattern, compares baked and runtime stacks and verifies the
four facings and walk directions against the original column lookup.
A separate temporary host comparison matched 29,568 rasterizations
across equipment, attack poses, monsters, terrain and partial assembly.

#### Dual SH-2 workload balancing and synchronization

The secondary starts as soon as the primary accepts the polygon view.
It reads the framebuffer pointer uncached, writes two identical scanline
offsets per longword and starts the fills. The primary projects corners
and lists creatures in parallel. The secondary waits for the list before
reading scene data, and the primary waits for the last fill before drawing.
COMM6 still marks completion before loose pieces can cross the split.

[The split](sh_src/poly_span.h) transfers two pixels to the faster CPU
for every 104 ticks of difference on the previous draw, up to 16 pixels
per frame. Each CPU keeps at least 64 pixels. This lets a large gap in
a busy room move the split quickly and leaves small differences alone.

| 320×112 in ares, 12 SNAP stations × 128 views | Mean median ticks | Worst ticks |
|---|---:|---:|
| Phase 2 | 3764 | 5490 |
| Paired scanline writes on the primary | 3738 | 5432 |
| Paired writes on the secondary, fixed midpoint | 4129 | 5967 |
| Early start, 96 ticks per pair | 3701 | 5403 |
| Early start, 104 ticks per pair | 3694 | 5365 |

The last build improved all 12 medians and all 12 worst frames against
Phase 2. The maze edge left 635 ticks of a 6000-tick render budget.
Dungeon 7 averaged 2114 ticks in rooms, 1623 in passages and 2532 in
fights over 32 pairs each, down from 2139, 1669 and 2556. All 96 sampled
framebuffer checksums matched. SNAP static RAM and padded ROM size were
unchanged. These are NTSC-U emulator results. Hardware timing remains open.

Use `make SNAP=2 POLY=2` and `tools/snapbench.py` for frame timing.
For a separate diagnostic run add `POLY_PROF=1` to the build. With the
same counters applied to both builds, the mean absolute difference in
draw times fell from 169 to 117 ticks. The primary spent 59 ticks
waiting for the secondary to finish drawing, down from 81. Its wait for
the clear rose from 48 to 59 ticks because the secondary now also sets
up the scanlines. These are averages of the reported station means.
The gap includes frames where the secondary finished first, so adding
it to the primary's waits would double count some of the time.

#### Resolution scalability

In ares NTSC-U, each SNAP run turned through 128 views at each of
12 stations. The table uses FRT ticks. A render taking 6000 ticks
uses about two vblanks. These are emulator results.

| Renderer | Mean station median | Worst | Crowded room median |
|---|---:|---:|---:|
| Phase 3 baseline | 3694 | 5365 | 4688 |
| Coarse | 3815 | 5652 | 4850 |
| **Wide** | **3771** | **5534** | **4773** |
| Fine | 5664 | 8441 | 7536 |

Wide adds 77 ticks to the baseline mean median and leaves 466 ticks
on the worst view. Coarse draws wider voxel spans using the same byte
loop and was slightly slower. Fine exceeded the two-vblank budget in
the crowded room. The wide dungeon 7 bot averaged 2176 ticks in rooms,
1668 in passages and 2628 in fights over 32 pairs each.

The earlier single-setting trials isolate the costs before adding live
switching. Single-pixel voxel edges alone measured 3705 / 5345
(mean median / worst), single-pixel texture sampling alone 3915 / 5680,
both horizontal changes 3932 / 5685, and doubling only the row count
5108 / 7400. The final renderer selects the texture loop once per quad.
It keeps the same camera framing across modes. In fine mode the second
offset in each line-table pair points to the following framebuffer row.

For a repeatable comparison, run `make SNAP=2 POLY=2 RES=1` followed by
`tools/snapbench.py --label wide`. Repeat with RES=0 and RES=2 using
different labels. Restore the game with `make`. A temporary host test
matched the two CPU bands against a single full-width render in 29,568
cases per mode. The coarse path also matched 96 sampled Phase 3
framebuffer checksums. The SNAP static RAM endpoint grew by eight bytes
to `0x0603e448` with no change in padded ROM size.

#### Visibility and geometry

The primary finds the occupied range of each map row and expands it for
creatures before projecting corners. Two neighbouring rows share corners,
so projection includes the outer edges of both. Both CPUs skip empty
margins in both passes. Gaps inside a row still break runs. Each CPU
also skips strips of eight voxel columns entirely outside its screen
band. A wall face checks each neighbouring cell once using the quarters
it touches. Only cut edges need projected midpoints.

| 12 SNAP stations in ares NTSC-U | Phase 4 mean median | Phase 5 mean median | Phase 4 worst | Phase 5 worst |
|---|---:|---:|---:|---:|
| Coarse | 3815 | 3681 | 5652 | 5399 |
| **Wide (Enhanced)** | **3771** | **3654** | **5534** | **5379** |
| Fine | 5664 | 5553 | 8441 | 8154 |

Every station median improved in all three modes. Wide saved 263 ticks
on the worst crowded-room frame (5227 to 4964). Its three shorter
passage tests all finished below 3000 ticks even at worst. The dungeon 7
bot averaged 2066 in rooms, 1601 in passages and 2573 in fights.

Fine's worst crowded-room frame fell to 8115 ticks. Two local peaks
increased in Fine, by 50 ticks in the dark room corner and 79 at the
maze edge. The latter is now the slowest view. In a separate
`POLY_PROF=1` run, floor runs averaged 2797 ticks on the primary there.
Native resolution still exceeds the 6000-tick target.

SNAP static RAM grew by 208 bytes for the row bounds. Padded ROM size
was unchanged. [The visibility test](tools/test_poly_visibility.c)
checks empty margins, actor insertion, shared corners and partial edges.
Temporary builds matched 96 sampled framebuffer checksums per mode against
Phase 4. A gameplay replay matched all five captures across MODE taps and
zoom. Timings are emulator measurements.

#### Phase 6A texture sampling

Wide and Coarse draw two aligned words per loop. Keeping the odd edge
pixels in the same SH-2 assembly block avoids spilling coordinates
between edge and word stores. Fine draws four single pixels per loop.
The first iteration handles the remainder in both paths. Both still
step right to left with the original fixed-point precision.

A host experiment truncated the two coordinates and their increments
to independent 16-bit lanes (12 and 13 fractional bits). Even with
no carry between lanes, 237,680 of 9,175,040 texture addresses changed
on a synthetic sweep of 128 headings over 320 × 224 pixels. The game
keeps separate 32-bit accumulators.

| 12 SNAP stations in ares NTSC-U | Phase 5 mean median | Phase 6A mean median | Phase 5 worst | Phase 6A worst |
|---|---:|---:|---:|---:|
| Coarse | 3681 | 3593 | 5399 | 5266 |
| **Wide (Enhanced)** | **3654** | **3562** | **5379** | **5223** |
| Fine (Native) | 5553 | 5450 | 8154 | 7997 |

Every station improved in both median and peak ticks across all three
modes. Wide has 777 ticks to spare against the 6000-tick target on
its slowest frame. The dungeon 7 bot averaged 2009 ticks in rooms,
1565 in passages and 2500 in fights. Fine still exceeds budget at
the maze edge and in the crowded room. A separate instrumented Fine
run reported higher primary floor time at the maze edge (3264 vs
2797 ticks), despite the lower uninstrumented frame time. Recheck
the component timers before using them to guide cache placement.

Temporary SH-2 tests matched a scalar reference in 2556 cases covering
widths 1 through 320, both texture masks and both store widths, with
guard bytes intact. All 96 sampled framebuffer checksums per mode and
five gameplay captures across MODE taps and zoom matched Phase 5.
The Wide SNAP static RAM endpoint and padded gameplay ROM size were
unchanged. Hardware timing remains unverified.

## Combat on screen

Rogue reports a fight as text. The renderer uses the same combat data to
animate attacks and defeats.

- A bump attack uses the wielded weapon’s own wind-up, contact and
  follow-through. Heavy weapons lift or sweep, and daggers and spears
  thrust.
- A monster that strikes at the hero jabs back a moment later. The linker's
  `--wrap=attack` routes Rogue's one call to `attack()` through
  `port/rogue_port.c`, which notes who struck.
- Whoever takes a hit flashes white. In Fixed angle, a neighboring enemy
  brings the camera in and chooses a room-aligned shot based on the matchup.
  That angle holds during the fight, and the camera eases back when they separate.
- A monster that is gone from Rogue's monster list died, and its sprite is
  thrown apart as loose voxels that fall, lie a moment and vanish. In 3D,
  nearby defeats swing behind the hero for the red spray and the opponent's breakup before returning
  to gameplay. A small stain stays on the death tile for the current floor.

### Creature attacks and weapon presentation

[The pose baker](tools/attack_poses.py) moves parts of the existing
A–Z models in their own coordinates before the ROM is built. It fills
short gaps at joints and keeps attacks inside the rotated 8×8 footprint.
Each pose has its own visibility runs. A creature's existing lunge timer
selects wind-up at 12–10 ticks left, contact at 9–6, recovery at 5–3
and rest below that. The reply delay holds the resting pose. The
perspective game and Bestiary share the models. The flat sprite view
keeps its existing sprites.

Switching to a different weapon type raises, displays and lowers it over
24 animation ticks. A new attack interrupts the display. This takes no
extra Rogue turn. The hero uses the existing equipment cache so armor
and weapon poses combine at runtime. Rogue's combat rules are unchanged.

The 78 extra poses occupy 117 KiB of cartridge data including the runs.
The padded game grew by 120 KiB to 3,244,032 bytes. The Enhanced SNAP
static RAM endpoint moved up 24 bytes. In ares NTSC-U, the 12-station
mean median rose from 3562 to 3591 ticks and the peak from 5220 to 5246.
A temporary stress scene surrounded the hero with an ice monster, bat,
snake, troll and dragon, cycling all five through attacks at once.
With the same movement and camera path, rigid models measured 4362
mean median and 6585 peak, animated models 4382 and 6581. That stress
case exceeds the 6000-tick target. Hardware timing is unverified.

[The column test](tools/test_poly_columns.c) checks the baked pose
variants, face connectivity, stack intervals and rotated neighbour
access. Run the commands at the top of the test after editing the models.

## Player death

The hero has a voxel skeleton under the body and armor. Slicing deaths
show the bones where the cut passes through them, with the body and
armor still visible around the exposed faces.

The camera pushes in to make the hero about 50 percent larger. The fatal
blow sends out a spray of red voxels while the hero is still standing.
A beat later, the equipped hero breaks into chunks that keep their model
colours. The camera circles the blood pool once over three seconds, then
pulls back while the dungeon fades to black. Rogue’s headstone shows
the cause of death and gold. Press Start on the headstone to begin again.

## Sound

Effects are played by the 68000 on the Mega Drive's PSG (`md_src/sound.c`),
once a frame, so they cost the SH-2s and the picture nothing. An effect is a
short list of per-frame pitch and loudness for one of the PSG's four
channels; effects on different channels play together. The primary SH-2
asks for them by setting bits in COMM10 (`sh_src/sfx.c`).

What is heard comes from what the game already knows: a step when the hero
starts across a cell, a swing or a hit when he strikes, a cry when he is
hurt, a crumble when a monster falls apart, chimes for gold and for
something picked up, a run down the scale on a new level, a fanfare for a
new rank, a blip in menus, and a dirge at the tombstone.

## Time

Rogue is turn based, and so is this: nothing moves until the hero does. A
turn is shown over 8 frames, so holding a direction walks smoothly and
monsters move as he moves. C rests a turn. (The port can hand Rogue a rest
command by itself when the pad is left alone, so that monsters keep moving:
set `IDLE_TURN` to a number of frames. Those turns run with the hunger
daemon switched off. It is off because the hero died of it.)
A `--More--` in the dungeon moves on by itself after a second, and the last
message stays up for a second and a half even though Rogue has wiped it.
The numbers are `STEP`, `IDLE_TURN`, `MORE_WAIT` and `MSG_HOLD` in
`sh_src/rogue_plat.c`.

## Controls

The main build defaults to the fixed-angle perspective camera. Tap X or Z
for a 90-degree turn, or hold MODE for a close view. In **A → Options**,
select **Camera** to toggle between Fixed angle and the original Free orbit.

| Pad | Rogue |
|---|---|
| D-pad, 8 directions | move, hold to keep walking. Attack by walking into a monster |
| A | command menu: inventory, eat, quaff, read, wield, wear, rings, zap, throw, drop, climb, discoveries, options, quit |
| B | search. In a menu or prompt: back out |
| C | rest one turn. In a menu: choose. At a yes/no prompt: no |
| Start | go down stairs when standing on them, otherwise pick up |
| any button | dismiss `--More--`, a text page or the tombstone |
| X, Y, Z, MODE | the camera: see "The 3D camera" |

When Rogue asks "which object?" a list of the pack opens. When it asks for a
direction, use the D-pad. At a yes/no prompt A is yes.
Item names in the controller lists omit Rogue's inventory letters. When a
pickup offers a shortcut, A closes the notice and C uses the item shown.

The Bestiary under **A → Options** shows creatures defeated in the current run.
Browse with Up/Down, turn with Left/Right and press A to play an attack.
On a six-button pad, Z steps through wind-up, contact, recovery and rest.
The camera holds its heading while stepping. MODE toggles a full-screen
close-up. On Player, X cycles weapons and Y cycles armor for preview
only. C cycles death previews, Start replays one and B exits.

For an unlocked gallery build, run `make BESTIARY=1`. After the
intro it opens the Bestiary with the entire roster available. B enters
the dungeon. Use `make` to restore the normal build.

### Phase 8A Bestiary rendering

The polygon builds draw the plinth and the actor separately at 320×224.
The actor uses the gameplay model, pose, column order and visibility
runs even when a lunge carries it beyond the plinth. The two SH-2s split
the picture at column 240 in the list and 160 in the close-up, leaving
the dungeon's adaptive split alone. Staged death poses, arrows and
debris use the polygon framebuffer's 512-byte row spacing after the
CPUs join. The ray path uses packed 320-byte rows.

The Bestiary requests a new picture every two video ticks, previously
four. Rotation and pose durations still follow elapsed video ticks.
The following ares NTSC-U measurements time rendering only. They
exclude menu drawing, buffer swaps and the wait between pictures.

| Native view | Old median ticks | New median ticks | Old peak | New peak |
|---|---:|---:|---:|---:|
| List | 6517.5 | 1780.5 | 8382 | 2723 |
| Full screen | 6760.5 | 1746 | 8466 | 3005 |

Temporary timing builds sampled the player and 26 monsters at rest
and in three attack poses, at four headings per pose in each view
(864 renders per build). Death sequences were checked separately.
In another build all 108 comparison frames matched a single full-width
draw. All 96 sampled Enhanced dungeon checksums matched Phase 7.
The 12-station dungeon mean median increased from 3591 to 3625 ticks
and the peak from 5246 to 5327. Hardware timing remains unverified.

### Phase 8B Bestiary voxel faces

In polygon builds the Bestiary reuses the room corner grid at one-voxel
spacing. The plinth and the actor share its projected endpoints, including
the extra rows reached during lunges. Each SH-2 visits stacks from far
to near, checking the actual neighbour at each height. It skips buried
faces and paints exposed tops and the two camera-facing sides as
perspective quads. Tops use shade 7, X sides 3 and Y sides 5.

In the list, adjacent faces of the same colour blend together. Press
MODE to inspect the model with a one-shade edge on each cube. Edge
shading uses the original face bounds before clipping to a CPU band.
The dungeon still draws its fast column boxes. Staged death effects
keep their separate animation renderer.

| Native view in ares NTSC-U | 8A median | 8B median | 8A peak | 8B peak |
|---|---:|---:|---:|---:|
| List | 1780.5 | 2072.5 | 2723 | 3229 |
| Zoom | 1746 | 2256 | 3005 | 3746 |

The same 864-render test above includes 432 samples per view. Times
are FRT ticks. All 108 sampled dual-CPU pictures matched a full-width
draw and 96 Enhanced gameplay checksums matched Phase 8A. The dungeon
mean median was 3591 ticks, with a peak of 5275. Each padded ROM grew
by 8 KiB. These results still need verification on a physical 32X.

### Bestiary close-up grid

The follow-up grid experiment darkens a shared edge once using the
material's own shade ramp. A small highlight just inside a vertical
face suggests a bevel. The list and the dungeon retain their previous
shading. In the unlocked Bestiary, press MODE and use Left/Right to
examine the edges while turning.

Across the same 432 zoom samples in ares the median rose from 2256
to 2425 ticks and the peak from 3746 to 4134. All 108 comparison
frames matched a single full-width draw. The padded ROM size stayed
at 3,252,224 bytes.

The current close-up keeps the shared edges and highlights but uses
the original one-step shadow on each material. Press MODE to zoom,
C to cycle deaths, and Start to replay one. Try the second finish
(Split for the hero or Sword for a creature). Zoom stays active and
loose fragments move at half speed in that view.

The Bestiary borrows temporary dungeon model storage for up to 960
body voxels and 96 impact particles. Each solid, non-shadow voxel of
the final pose gets a trajectory, including any gear still in that
pose. The fragments spin around their vertical axes in flight and
keep their landing angles on the floor. Pummel and Mace
keep their pool effect. Dungeon combat keeps its 96-particle limit
and samples the body as before.

### Phase 9 fatal encounters

Use `make ENCOUNTER=2` to stage every fatal outcome reported by Rogue.
The hero wears the current equipment. A monster uses its own attack
poses, including a dragon firing from range and an ice monster causing
hypothermia. Trolls and yetis compress the hero before a low burst.
Arrow and dart traps and the hero's reflected bolts enter from off
screen. Starvation gets a solitary collapse and a slow pullback without
a blood pool. Rogue retains the original death cause, score and epitaph.
Use `make` for the regular game without the close-ups.

Use `make ENCOUNTER=1` for a looping showcase before the first turn.
Left and Right change scenes, A or Start replays the current scene,
and B enters the dungeon. The graveyard runs to completion. The order
is dragon fire, hypothermia, crushing, arrow, dart, lightning, starvation,
reflected ice, reflected flame and a kestrel strike. Both builds require
the default textured polygon renderer. The backdrop flashes white on
entry.

At 60 Hz the close-up lasts about eight seconds. The camera pushes in on
contact and holds for 12 video ticks. It follows the hero's recoil
and the first ten slow-motion particle steps. The closing shot frames
the fallen hero and any surviving attacker together. All cubes remain visible in
flight. The first 60% to land disappear on contact. The next 10%
dissolve over one second, and the last 30% stay through the final
hold. Landing order follows physics ticks and leaves Rogue's random
state alone. Flames turn to ash on contact. The scene drains to
grayscale except for the red pool when present. The
finished frame stays on screen for 120 video ticks, then fades to
black over 48 ticks using palette updates alone before the graveyard.

The scene stages both actors on a separate stone floor. The two SH-2s
draw a shared 320×224 view. A single
projected grid covers both actors. The floor and growing pool use
the remaining grid storage. Palette entries 2–4 supply the pool's
three reds independently of monster and equipment colors.
The Bestiary particle system breaks up the dressed hero at the end of
the recoil. The clock advances in video ticks so slower renders skip
intermediate poses.

### Drawing loose cubes

The perspective renderer projects the eight corners of each body
fragment. The top and both visible sides share vertical edges. The
rotation comes from flight time and launch velocity and uses no extra
random draws. Fine impact spray still uses small dots.

During polygon close-ups the SH-2s share a back-to-front list in the
temporary dungeon cell storage. Depth is grouped in quarter-voxel
intervals. This is approximate where cubes intersect, and fragments
overlay the standing actor. The regular dungeon keeps its own map.
Run the clipping and band tests with the compiler command at the top
of `tools/test_debris.c`.

## Text

Text is drawn on the Mega Drive layer, 40 columns of an 8x8 font, in front of
the 32X picture. `sh_src/rogue_plat.c` decides what Rogue is waiting for from
where it left the cursor and what the message line says, then shows the
matching screen. Rogue's 80 column message line wraps into a framed dialogue box,
and its stats feed a framed HUD with a health meter and pixel icons for
depth, gold, strength, armor and experience. The health meter turns red
at a quarter health. Controller lists scroll when the choices would
otherwise overlap the status panel. Continuation prompts appear in the
box footer with controller labels.

When Rogue asks which object, the list offers only what fits the question:
potions to quaff, scrolls to read, and for a scroll that identifies one kind
of thing, that kind. Anything can be wielded or thrown, so those two list
the whole pack. The port learns what Rogue wants by having the linker route
`get_item` through it (`--wrap`), as it does `attack`. Before this an identify scroll listed everything, refused all but
one line of it, and could not be backed out of.

Questions a keyboard answers with one key are lists too. The table `asks`
in `sh_src/rogue_plat.c` holds the words that give a question away and a
key for each line: Discoveries asks which kind (everything, potions,
scrolls, rings, wands and staffs) and a ring asks which hand. "What do you
want to call it?" offers a few short names (`guesses`, in the same file)
and types the one chosen. A question that is in neither gets A for yes, C
for no and B to back out.

## Tools

- `make shot` writes the voxel picture after FRAMES frames.
- `tools/screen.py --frames N --input keys.csv` prints Rogue's own 80x24 text
  screen from emulated RAM. Use it to tell a game bug from a render bug.
- `tools/frametimes.py --frames N --input keys.csv` reports render time per
  frame in FRT ticks (5.56 us each; a 60 fps frame has about 3000).
- `make BOT=1 && tools/botrun.py --frames 36000` plays the game with no
  pad. The bot (`port/bot.c`, test builds only) collects what lies on each
  level, tries it, fights what stands next to it and takes the stairs; it
  cannot die or starve. The tool saves screenshots and contact sheets to
  `shots/bot/` and prints the level reached over time, frame times and the
  final screen. Ten emulated minutes take about five and reach level 19.
  Run plain `make` afterwards to get the playable ROM back.
- `tools/mbench.sh` times the 3D view on a MiSTer: it builds `make BENCH=7`
  (dungeon 7, the hero standing still, the camera going round him, so every
  run draws the same 256 frames), starts it there, and brings back a
  screenshot with the mean and worst frame on it. The same ROM twice gives
  the same number to within a tick or two. `tools/mbench.sh out.png RES=0`
  times another resolution. Without RES it measures 320×112.
- `tools/profile.py prof.csv` turns `ares-headless --profile prof.csv` into
  time by function; `tools/raysize.sh` lists the size of what runs from RAM.
- Input scripts are `frame,button,value` lines. For a normal build, press Start at
  frame 470 or later to enter from the finished title, or press and
  release Start once to skip the animation, then press again to play.
  For BOT or BENCH builds, press Start at frame 150.

## Credits and licenses

This project is free: BSD 3-clause, see `LICENSE`. The parts below came from
elsewhere and keep their own terms.

- Boot code, linker scripts and Makefile base: Marsdev 32X skeleton by Andrew
  DeRosier, MIT.
- Build flags, the `.ramtext` section, unsolicited pad publishing and the
  deploy probe are lessons carried over from 32x-builder.
- The floor and wall-cap material maps adapt `floor_stone.png`
  and `wall_brick_sand_center.png` from Kenney's Retro Textures Fantasy (CC0).
- `md_src/font.s`: generated by `tools/gen_font.py` from font8x8_basic by
  Daniel Hepper, public domain (IBM VGA glyphs).
- `third_party/SH2ZAM/`: fixed-point math by the SH2ZAM contributors, MIT,
  a subset checked byte for byte against upstream. See its `UPSTREAM.md`.
- `rogue/`: Rogue 5.4.4, unmodified (BSD 3-clause, Michael Toy, Ken Arnold,
  Glenn Wichman). See `rogue/UPSTREAM.md`. `rogue/LICENSE.TXT` must ship with
  any ROM release.

## Inspiration

- 3D Dot Game Heroes (Silicon Studio, 2009), for the idea of an old flat
  game stood up in voxels. None of its art or assets are used here.
