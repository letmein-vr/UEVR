# Quad views, single pass and the other STALKER 2 changes

What the branch `stalker2-quad-views` adds to `letmein-vr/UEVR` (`merge-ue57-2026-12-15`), for anyone who wants to merge or build it. Every part explains itself in the comment at the top of its file.

## Building

1. As in [COMPILING.md](../COMPILING.md): the UESDK submodule needs a GitHub account that is linked with Epic Games.
2. This branch needs two changes to UESDK on top of `letmein-vr/UESDK` `7375ab4e` (object checks without a system call for each field, and the gameplay statics class found once). The submodule points to `optimumbox/UESDK`, branch `stalker2-quad-views`, which is `7375ab4e` with these two and nothing else. Without access to it, take `7375ab4e` and run `git apply ../../../patches/UESDK-stalker2-quad-views.patch` inside the submodule. No quad view code lies in UESDK.
3. `cmake -B build -A x64`, then `cmake --build build --config Release --target uevr`. The DLL is `build/bin/uevr/UEVRBackend.dll`.

**Ship `dxcompiler.dll` beside `UEVRBackend.dll`** (1.8.2502 or newer, for example from the Windows SDK 10.0.26100, `bin\10.0.26100.0\x64`). The two-view shaders are made with it while the game runs. Without it each shared draw is given to the card twice; the log then says `Two views per draw: off`. The version of the 2020 SDK (10.0.19041) crashes on the game's shaders. `dxil.dll` is not needed.

The compiled shaders are in the repository. After a change to a `.hlsl` or `.fx` file run `src/mods/vr/shaders/compile_shaders.bat`.

## How a frame with quad views is made

* The game renders four views in a 2x2 grid instead of two eyes: two coarse ones with the whole field of view and two sharp ones around the gaze. `FFakeStereoRenderingHook.cpp` sets them up; `Stalker2QuadCode.hpp` finds the places in the game that have to accept four views.
* Quad views and single pass belong together. If something that single pass needs is not found, the quad views do not start, and the UEVR menu says why.
* A sharp view has the eye point of its coarse view, so one draw serves both: the pipelines get twins that use view instancing. Shadows, lighting and culling are shared across the views as well.
* DLSS or FSR runs once per view. The compositor then puts the grid together into two eyes, in the same texture.

## Where to start when merging

The changes to existing files are mostly calls into the files below. Most of them are in `VR.cpp`, `FFakeStereoRenderingHook.cpp`, `D3D12Component.cpp`, `D3D12Hook.cpp` and `runtimes/OpenXR.cpp`. Settings: everything named `VR_Quad...`, `VR_SharedEyes`, `VR_LensMask...`, `VR_SteadyCamera`, `VR_BridgeStraight`.

The addresses in the game are found by patterns, never fixed. When one is not found after a game update, that part stays off and the log says so.

## Files

### The four views

| File | What it does |
| --- | --- |
| [`QuadViews.hpp`](../src/mods/vr/QuadViews.hpp) | Eye-tracked quad views: where the four views go, and what each one sees |
| [`QuadViewCompositor.hpp`](../src/mods/vr/QuadViewCompositor.hpp) | Records the pass that turns the 2x2 grid of quad views into two whole eyes, in the same texture |
| [`quad_views_composite.fx`](../src/mods/vr/shaders/quad_views_composite.fx) | Turns the 2x2 grid of quad views into two whole eyes side by side |
| [`EyeGaze.hpp`](../src/mods/vr/EyeGaze.hpp) | Where the player looks, from the headset's own OpenXR runtime (XR_EXT_eye_gaze_interaction) |
| [`QuadViewGaze.hpp`](../src/mods/vr/QuadViewGaze.hpp) | Where each eye looks, from the CheekyFoveatedDLSS OpenXR layer when it is installed |
| [`SteamVrFrame.hpp`](../src/mods/vr/SteamVrFrame.hpp) | What eye-tracked quad views and the frame lock need from SteamVR when the game runs through OpenVR instead of OpenXR. Pure arithmetic apart from GazeSource; tested on its own (tests/QuadViewsTests.cpp) |
| [`HiddenArea.hpp`](../src/mods/vr/HiddenArea.hpp) | The part of an eye's picture that the headset's lens never shows, as rectangles to fill in the depth buffer before anything is drawn: what lies there is then rejected and never shaded |
| [`Stalker2QuadCode.hpp`](../src/mods/vr/Stalker2QuadCode.hpp) | Finds, in Stalker 2's code, what has to change before the renderer accepts four views |
| [`DlssPreset.hpp`](../src/mods/vr/DlssPreset.hpp) | DLSS runs once per view, and most of its cost does not depend on the size |
| [`FsrInput.hpp`](../src/mods/vr/FsrInput.hpp) | FSR for the quad views |

### Single pass (one draw for two views)

| File | What it does |
| --- | --- |
| [`CommandListHooks.hpp`](../src/mods/vr/CommandListHooks.hpp) | The command list calls quad views follow, hooked in Direct3D's own function tables: draws are counted per view (ViewDrawCounters.hpp) and, in the passes connected to single-pass drawing, repeated for the inner view (PairedDraws.hpp) |
| [`PairedDraws.hpp`](../src/mods/vr/PairedDraws.hpp) | Draws one view's meshes into a second view while the first is recorded, so the engine prepares and submits them once |
| [`PipelineTwins.hpp`](../src/mods/vr/PipelineTwins.hpp) | Makes a two-view twin of each of the game's pipelines that a shared pass draws with (DxilCameraPatch.hpp), on threads of its own |
| [`Stalker2Pipelines.hpp`](../src/mods/vr/Stalker2Pipelines.hpp) | Reads the recipes of STALKER 2's graphics pipelines from the engine's own list of them (FD3D12PipelineStateCacheBase:: LowLevelGraphicsPipelineStateCache) |
| [`DxilCameraPatch.hpp`](../src/mods/vr/DxilCameraPatch.hpp) | NVIDIA's multi-view rendering for a game whose shaders we do not have, the Direct3D 12 way: view instancing.  One draw runs once per view with SV_ViewID telling the views apart |
| [`DxilViewPatch.hpp`](../src/mods/vr/DxilViewPatch.hpp) | Lets one of the game's pixel shaders run for the inner view inside the outer view's draw.  Both views see the same picture, the inner one magnified, and the engine's constants describe the outer one |
| [`DxilMaterialPatch.hpp`](../src/mods/vr/DxilMaterialPatch.hpp) | Lets one run of a Nanite material's compute shader shade the pixels of every view.  The engine sorts a picture's pixels by material and starts one job per material |
| [`MaterialTwins.hpp`](../src/mods/vr/MaterialTwins.hpp) | One run of each Nanite material for all views |
| [`InnerSkip.hpp`](../src/mods/vr/InnerSkip.hpp) | Leaves objects out of the inner views' depth and main draws that lie wholly outside both of them |
| [`CallOriginal.hpp`](../src/mods/vr/CallOriginal.hpp) | Runs the game's own function behind one of our hooks without a lock around it. safetyhook's call() holds the hook's mutex until the function returns: work the game spreads over many threads then goes through one after the other, and the render thread waits |

### Frame warp with quad views

| File | What it does |
| --- | --- |
| [`FrameWarp.hpp`](../src/mods/vr/FrameWarp.hpp) | The frame warp for quad views: one eye's outer and inner view are drawn a frame, the other eye's two are made from that eye's last picture and the one just drawn (shaders/quad_views_warp.fx) |
| [`QuadAfwWarp.hpp`](../src/mods/vr/QuadAfwWarp.hpp) | UEVR's own frame warp, made for Alternate Frame Warping, for the two views of an eye (shaders/afw_*.hlsl, shaders/quad_views_afw.hlsl). "Quad Views: Frame Warp by UEVR" chooses between it and the one above |
| [`quad_views_warp.fx`](../src/mods/vr/shaders/quad_views_warp.fx) | The frame warp for quad views: one eye is drawn a frame, and the other eye's outer and inner view are made here from A, that eye's own last picture, and B, the picture just drawn for the other eye, with the depth of both |
| [`WarpChoice.hpp`](../src/mods/vr/WarpChoice.hpp) | Frame warp for quad views comes in two steps |
| [`WarpRecorder.hpp`](../src/mods/vr/WarpRecorder.hpp) | Records what the frame warp works with, so that it can be done again without the game (tests/WarpReplay.cpp) and compared with the picture the same eye really gets one frame later |

### OFXR-Bridge

| File | What it does |
| --- | --- |
| [`HeadsetPath.hpp`](../src/mods/vr/HeadsetPath.hpp) | The way of a frame to the headset, chosen frame by frame: through OFXR-Bridge, or straight to SteamVR past it.  With frame generation off the bridge lets the game begin a frame only once the one before was DELIVERED. The game's 7 ms of driver thread and 7 ms of card then come one after the other, which never fits into 11.1 ms, and after the first miss it falls back to a way that brought 33 of 98 pictures a second to the headset (2026-12-29) |
| [`HeadsetPathCalls.hpp`](../src/mods/vr/HeadsetPathCalls.hpp) | From here on the calls that decide which way a frame goes to the headset lead through HeadsetPath.hpp |
| [`AutoStraight.hpp`](../src/mods/vr/AutoStraight.hpp) | OFXR-Bridge's Auto with 1x allowed: generated frames only while the game can not hold the headset's rate by itself |
| [`BridgeState.hpp`](../src/mods/vr/BridgeState.hpp) | What OFXR-Bridge is doing right now, asked of itself (its provider_api.hpp) |
| [`BridgeCamera.hpp`](../src/mods/vr/BridgeCamera.hpp) | Tells OFXR-Bridge which camera each DLSS call belongs to |
| [`BridgeGuides.hpp`](../src/mods/vr/BridgeGuides.hpp) | With the frame warp one eye is made, not drawn, so OFXR-Bridge finds no DLSS call for it and generates nothing |
| [`DeliveryGuard.hpp`](../src/mods/vr/DeliveryGuard.hpp) | OFXR-Bridge gives SteamVR a queue of its own |
| [`EmptyFrameGuard.hpp`](../src/mods/vr/EmptyFrameGuard.hpp) | OFXR-Bridge ends a frame WITHOUT any picture when no new one is ready in time and it may not repeat its last one (it lets go of pictures that a newer one has overtaken, and then its last one no longer counts) |

### Steady picture

| File | What it does |
| --- | --- |
| [`FrameLock.hpp`](../src/mods/vr/FrameLock.hpp) | One fresh head position per frame, and every picture goes out with the position it was drawn from |
| [`SteadyCamera.hpp`](../src/mods/vr/SteadyCamera.hpp) | The game turns the view with the animated head: while sprinting, and with each shot |
| [`FrameArrival.hpp`](../src/mods/vr/FrameArrival.hpp) | How early each picture reaches the headset's software: when the frame was allowed to start, when it was handed over and when the graphics card had finished it, all in milliseconds before the moment it is meant to be seen |
| [`FrameArrivalWatch.hpp`](../src/mods/vr/FrameArrivalWatch.hpp) | FrameArrival.hpp's counting, fed from the real frames |

### Processor time

| File | What it does |
| --- | --- |
| [`VisibleCheck.hpp`](../src/mods/vr/VisibleCheck.hpp) | "Can the player see this?" is asked for every person and many of their parts, several times a frame, and each time the game works out the whole camera anew, 22 KB of code, for the same answer |
| [`SameCamera.hpp`](../src/mods/vr/SameCamera.hpp) | The camera's matrices, worked out once and used again while the camera is the same (VisibleCheck.hpp), and where the game asks for them |
| [`QuestChecks.hpp`](../src/mods/vr/QuestChecks.hpp) | The game goes through its quest checks ("is the player near this place yet?") a slice at a time when time is short, and carries on where it stopped in the next frame |
| [`QuestChecksPace.hpp`](../src/mods/vr/QuestChecksPace.hpp) | How many of the game's quest checks to do in a frame (QuestChecks.hpp), and where that code is |
| [`RainPicture.hpp`](../src/mods/vr/RainPicture.hpp) | The game keeps a picture of what is under a roof, for the wet ground |
| [`RainPicturePlace.hpp`](../src/mods/vr/RainPicturePlace.hpp) | When the game's rain picture (RainPicture.hpp) would come out the same as last time, and where its code is |
| [`SpareMemory.hpp`](../src/mods/vr/SpareMemory.hpp) | After every clean-up of unused objects the engine hands all its spare memory back to Windows: it empties the reserves of every thread, waits for each of them to do so, and frees the pages the drawing threads are about to ask for again |
| [`SpareMemoryRule.hpp`](../src/mods/vr/SpareMemoryRule.hpp) | When the game's spare memory has to go back to Windows (SpareMemory.hpp), and where the code for it is |
| [`CardMemoryMemo.hpp`](../src/mods/vr/CardMemoryMemo.hpp) | The game asks Windows how much of the card's memory is free before each batch of work it hands over, some eleven times a frame, and each time costs a call into the system on the thread the frame's end waits for |
| [`UploadMemoryCopy.hpp`](../src/mods/vr/UploadMemoryCopy.hpp) | Copies out of upload memory |
| [`DriverThreads.hpp`](../src/mods/vr/DriverThreads.hpp) | The graphics driver makes shaders faster in the background, on four threads at once, each time things come into view for the first time |
| [`NameLookup.hpp`](../lua-api/lib/include/NameLookup.hpp) | What a name means for a class, by the text just as Lua holds it |
| [`ScriptMemory.hpp`](../lua-api/lib/include/ScriptMemory.hpp) | The memory of one script state |
| [`ScriptGcPacer.hpp`](../lua-api/lib/include/ScriptGcPacer.hpp) | When to clean up a script's memory step by step |
| [`GuardedCopy.hpp`](../src/utility/GuardedCopy.hpp) | Copies memory that may be gone: false instead of a crash |
| [`PageAccess.hpp`](../src/utility/PageAccess.hpp) | "May this memory be read, written, run?", without VirtualQuery's price |
| [`ImageCodeRanges.hpp`](../src/utility/ImageCodeRanges.hpp) | "Is this address code of the game's own program?", answered from memory after the first time |
| [`MissingGamepad.hpp`](../src/utility/MissingGamepad.hpp) | XInputGetState for a gamepad that is not there searches Windows' device list, every time: 0.06 ms of the game's main thread each frame for everybody who plays without one |

### Starting

| File | What it does |
| --- | --- |
| [`MenuWait.hpp`](../src/mods/vr/MenuWait.hpp) | Injected early, the mod sleeps until Stalker 2 opens its main menu, which it does only after its shaders are done and the "press any key" screen is passed |

### Measuring and logs

| File | What it does |
| --- | --- |
| [`FrameParts.hpp`](../src/mods/vr/FrameParts.hpp) | Where a frame's time goes between the game, render and presenting threads |
| [`CpuTimes.hpp`](../src/mods/vr/CpuTimes.hpp) | How much processor time a frame really costs |
| [`ThreadTimes.hpp`](../src/mods/vr/ThreadTimes.hpp) | What fills the processor: every ten seconds, how long each of the program's threads really ran per frame |
| [`GpuTimes.hpp`](../src/mods/vr/GpuTimes.hpp) | What the graphics card did for this program: how long its busiest engine ran, and how much of its memory is in use |
| [`GpuProfiler.hpp`](../src/mods/vr/GpuProfiler.hpp) | Times every step a few frames give the graphics card: each compute dispatch, and each stretch of draws into the same targets and viewport |
| [`ViewDrawCounters.hpp`](../src/mods/vr/ViewDrawCounters.hpp) | Counts the draw calls the game records into each viewport, to see what every extra view costs before and after single-pass drawing |
| [`SpeedTest.hpp`](../src/mods/vr/SpeedTest.hpp) | A test of about a minute, started from the menu with the headset on: the usual settings and one change at a time, in turns, to show what a frame waits for with the real headset software |
| [`SpikeWatch.hpp`](../src/mods/vr/SpikeWatch.hpp) | Why a single frame took long |
| [`StallWatch.hpp`](../src/mods/vr/StallWatch.hpp) | Says in the log why the game stood still |
| [`BusyWatch.hpp`](../src/mods/vr/BusyWatch.hpp) | Says in the log what the game thread is doing when it works far too long in every frame, and with which objects |
| [`CrashRecord.hpp`](../src/mods/vr/CrashRecord.hpp) | What the card was doing when it was reset, as Windows recorded it (DRED) |
| [`ScriptLines.hpp`](../lua-api/lib/include/ScriptLines.hpp) | Only for measuring: which script lines the interpreter spends its instructions on |

## Tests

* `quad-views-tests <path of Stalker2-Win64-Shipping.exe>`: the arithmetic, the shader patches, and that every place in the game is found. Without the path the last part is left out.
* `quad-views-d3d12-tests composite`, `warp`, `guard`, `guard top`, `way`, `busy`: the same on a real graphics card.
* `warp-replay`: does a recorded frame warp again and scores it against the picture that eye really got next.
* `tools/view-instancing-probe`: small programs that ask the driver what view instancing costs and allows.

Tested with the Steam version on an NVIDIA RTX 4090. AMD and Intel cards are untested.
