# <img src="assets/brand/orbelio-icon.png" width="40" height="40" alt="" /> Orbelio

[English](README.md) · **简体中文**

Orbelio 是一个面向 Windows 的 3D 和 4D Gaussian Splatting 查看器，结合 Qt Quick 界面与独立的 Vulkan 渲染器。它将场景数据与渲染实现解耦，让静态模型、逐帧序列和连续时间场景共用同一个视口。

[项目特点](#项目特点) · [快速上手](#快速上手) · [从源码构建](#从源码构建) · [打包](#打包)

## 项目特点

- **统一的 3D 和 4D 查看体验。** 支持多种静态模型格式、PLY 序列和连续时间 FDU 4DGS。4D 场景在同一套空间数据上加入时间信息，复用 3D 的渲染流程。
- **可替换的渲染后端。** 界面与渲染器独立，后端可以替换，现有视口可以继续使用。
- **面向实时交互。** 旋转相机或跳转 4D 时间时，尽量复用已上传的场景数据。渲染结果直接交给界面显示，减少每帧的数据搬运。

## 快速上手

解压 Windows x64 便携包，运行目录中的 `orbelio_viewer.exe`。需要支持 Vulkan 1.3 的 GPU 和驱动。用 **Open**、**Ctrl+O** 或拖放打开文件。

| 想查看 | 打开 |
| --- | --- |
| 静态 3D 模型 | 普通或压缩 PLY、SOG、SPZ、SPLAT、KSPLAT |
| PLY 帧序列 | `.gsseq` 清单 |
| FDU 4DGS 场景 | `.fdu4d` 文件 |
| Dynamic 3D Gaussians | 原始 `params.npz` 文件 |

PLY 序列的二进制帧按最多 4 MiB 的块读取。ASCII PLY 帧按整文件读取，受输入预算限制。播放时，如果解码帧缓存有空间，查看器可提前读取下一帧。使用 `--sequence-preview` 可在首批高斯可见后继续播放，显式跳转也会取消过期帧读取。超预算的二进制帧会均匀抽样，遵守 CPU、帧缓存以及可选的 `--gpu-preview-mib` 驻留上限。

使用 `--gpu-preview-mib 96` 可将 FDU 模型页驻留限制在 96 MiB，并优先显示对请求时间贡献较大的页。模型超出预览或 CPU 预算时，查看器从磁盘按需解码。CPU 侧的解码驻留和替换页计入 `--cpu-budget-mib`，GPU 侧的暂存、渲染缓冲和图像计入独立的 `--gpu-budget-mib` 总分配上限。省略预览选项即可使用完整画质。

`--gpu-preview` 根据可用内存自动选择模型驻留上限，并随资源压力调整。资源面板分别显示可用上限、可申请上限与当前需求。可用上限取当前空闲内存的 90%，可申请上限更低。GPU 当前需求包括模型数据和本帧上传，其他渲染分配另有明细。

性能面板单独显示 Qt 送显间隔、渲染完成间隔和跳转延迟。

左键拖动环绕，滚轮缩放。视口获得焦点后，按 **F** 适配场景，按 **R** 重置相机。打开序列或 4D 场景后，可用时间轴播放和跳转。

### Dynamic 3D Gaussians

直接打开[官方 `params.npz` 检查点](https://github.com/JonathonLuiten/Dynamic3DGaussians#run-visualizer-on-pretrained-models)。Orbelio 根据归档中的数组结构自动识别模型，使用作者的初始相机，以 20 FPS 播放。未压缩数组按帧偏移直接读取。Deflate 压缩数组按需解码，并在 CPU 内存预算内复用跳转检查点。

需要与其他工具交换数据或自定义播放速率时，可用安装了 NumPy 的 Python 转成 PLY 序列。

```powershell
python scripts/convert_dynamic_3dgs.py path/to/params.npz path/to/new-sequence
```

打开输出目录中的 `scene.gsseq`，并保留同目录的 PLY 帧和相机文件。用 `--fps` 指定播放速率。自采场景可以在 Orbelio 中调整并保存初始视角。

切帧时选区按源高斯行号保留，修改只写入当前帧。清单里的 `trackedGaussians` 声明每帧源点数固定、行顺序一致，只用于导出器能保证对应关系的序列。

## 从源码构建

在 Windows 上安装 Git 和 MSYS2，将 MinGW x64 的 `bin` 加入当前 PowerShell 的 PATH。然后在仓库根目录运行：

```powershell
# 首次配置依赖
.\scripts\install-environment.ps1

.\scripts\build.ps1 -Configuration Release
.\scripts\run.ps1 -Configuration Release
```

调试时可将构建与启动命令中的 `Release` 改为 `Debug`。构建时加 `-Test` 可运行 CTest。

## 打包

```powershell
.\scripts\package-windows.ps1
```

脚本会在 `out/packages/` 生成带运行依赖的 Windows x64 便携目录。分发时将整个目录压缩成 ZIP。
