# <img src="assets/brand/orbelio-icon.png" width="40" height="40" alt="" /> Orbelio

**English** · [简体中文](README.zh-CN.md)

Orbelio is a Windows viewer for 3D and 4D Gaussian Splatting. It combines a Qt Quick interface with an independent Vulkan renderer. Separating scene data from the rendering implementation lets static models, frame sequences, and continuous-time scenes share one viewport.

[Features](#features) · [Quick start](#quick-start) · [Build from source](#build-from-source) · [Packaging](#packaging)

## Features

- **One viewer for 3D and 4D.** Orbelio supports multiple static model formats, PLY sequences, and continuous-time FDU 4DGS. A 4D scene adds timing information to the same spatial representation and shares the 3D rendering pipeline.
- **Replaceable rendering backend.** The interface and renderer are separate, so another backend can work with the existing viewport.
- **Built for real-time interaction.** Orbelio reuses uploaded scene data when you move the camera or seek through a 4D scene. Rendered images go directly to the interface, reducing per-frame data transfers.

## Quick start

Extract the portable Windows x64 package and run `orbelio_viewer.exe` from the extracted folder. You need a GPU and driver that support Vulkan 1.3. Open a file with **Open**, **Ctrl+O**, or drag and drop.

| To view | Open |
| --- | --- |
| Static 3D model | Standard or compressed PLY, SOG, SPZ, SPLAT, KSPLAT |
| PLY frame sequence | A `.gsseq` manifest |
| FDU 4DGS scene | A `.fdu4d` file |
| Dynamic 3D Gaussians | The original `params.npz` archive |

PLY sequences read binary frames in blocks of up to 4 MiB. ASCII PLY frames use the whole-file input budget. During playback, the viewer can prefetch one frame into the decoded-frame cache when space is available. With `--sequence-preview`, playback advances after the first visible batch and an explicit seek cancels obsolete frame reads. Oversized binary frames use a deterministic sample that fits the CPU, cache, and optional `--gpu-preview-mib` residency limits.

Use `--gpu-preview-mib 96` to limit FDU model pages to 96 MiB and prioritize pages by their contribution at the requested time. The viewer decodes selected pages from disk when the model exceeds its preview or CPU limits. `--cpu-budget-mib` bounds decoded CPU residency, including replacement pages, and the separate `--gpu-budget-mib` limit covers staging, rendering buffers, and images. Omit the preview option for full-quality rendering.

`--gpu-preview` chooses a model residency limit from live memory and adjusts it under pressure. The resource panel shows usable memory at 90% of current free memory, the smaller allocation ceiling, and current managed demand. The GPU demand figures cover model data and the current upload. Other rendering allocations have separate rows.

The timing panel reports the interval between frames queued for presentation by Qt separately from render completion and seek latency.

Drag with the left mouse button to orbit and scroll to zoom. With the viewport focused, press **F** to fit the scene or **R** to reset the camera. Use the timeline to play or seek through sequences and 4D scenes.

### Dynamic 3D Gaussians

Open an [official `params.npz` checkpoint](https://github.com/JonathonLuiten/Dynamic3DGaussians#run-visualizer-on-pretrained-models) directly. Orbelio identifies it by its array layout, uses the author's opening camera, and plays it at 20 FPS. Stored arrays are read directly at the requested frame offsets. Deflated arrays are decoded on demand and reuse seek checkpoints within the CPU memory budget.

For interoperability or a custom playback rate, export to PLY with Python and NumPy.

```powershell
python scripts/convert_dynamic_3dgs.py path/to/params.npz path/to/new-sequence
```

Open `scene.gsseq` in the output directory. Use `--fps` to set its playback rate. Keep the manifest, PLY frames, and camera sidecar together. For a custom capture, move the camera and save an opening view in Orbelio.

Gaussian selection follows the source row across frames. Edits apply to the current frame. A `trackedGaussians` manifest field declares both the constant source count and stable row order. Use it only for sequences whose exporter preserves that correspondence.

## Build from source

Install Git and MSYS2 on Windows, then add the MinGW x64 `bin` directory to your PowerShell PATH. Run the following from the repository root:

```powershell
# Install dependencies on first setup
.\scripts\install-environment.ps1

.\scripts\build.ps1 -Configuration Release
.\scripts\run.ps1 -Configuration Release
```

For debugging, replace `Release` with `Debug` in both commands. Add `-Test` to the build command to run CTest.

## Local MCP inspection

Start the Viewer with `--local-inspection` and copy the `Orbelio-control-…` endpoint from its startup log. Build the stdio executable with `cargo build --release --locked --manifest-path src/apps/control/mcp/Cargo.toml`.

Set the MCP client's command to `orbelio-mcp` and pass the endpoint name as its sole argument. Call `orbelio_list_instances` to obtain the instance ID, then use `orbelio_get_context` to find the current scene and viewport IDs. This profile exposes scene details and performance summaries over the same-user local connection. Start a new sidecar with the new endpoint when switching Viewer instances.

`orbelio_get_context` reports the current control state and the latest GPU-completed viewport snapshot. The completed snapshot carries its own camera, render settings, time, physical dimensions, content version, and frame ID. The performance summary reports the snapshot ID of the frame it measured.

For camera writes, start the Viewer with `--local-camera-control` and give the sidecar the resulting `Orbelio-camera-control-…` endpoint. Pass the current camera revision and a unique request ID to set, fit, or reset the camera. Poll `orbelio_get_operation` for the GPU-completed snapshot. Retries with the same parameters return the existing result while its operation is in the recent history.

Use `--local-viewport-control` to also allow changing the Gaussian limits, attribute view, and attribute range. Pass the `renderRevision` reported by `orbelio_get_context` to `orbelio_set_render_settings`. The completed operation reports the resulting settings and frame.

Use `--local-scene-root <directory>` to also enable opening and unloading scenes. The Viewer advertises this directory as the `models` root. Submit relative paths to single-file PLY, FDU4D, Dynamic 3D Gaussians NPZ, SPZ, Splat, or KSplat models. Opening completes on the first rendered model frame. Unloading completes when the renderer reports an empty scene. A pending open can be cancelled by operation ID.

For a model with a timeline, use the same endpoint with `timelineRevision`. `orbelio_set_playback` acknowledges playing and loop changes when applied. `orbelio_seek` pauses playback and completes when the target frame reaches the requested readiness level. PLY sequences resolve a time to its source frame, while FDU evaluates at the clamped time.

Add `--local-output-root <directory>` to enable PNG capture and camera JSON export. Pass the current completed `snapshotId` to capture or export. Pause playback before capturing. If the viewport advances before readback, fetch the latest completed snapshot and retry with a new request ID. Retrieve the result with `orbelio_get_artifact` using its artifact ID. The four most recent artifacts remain available until the Viewer exits. To also write a file, use the `artifacts` root ID and a relative `.png` or `.json` path. Existing files require explicit overwrite.

## Packaging

```powershell
.\scripts\package-windows.ps1
```

The script creates a portable Windows x64 folder with its runtime dependencies under `out/packages/`. Zip the entire folder for distribution.
