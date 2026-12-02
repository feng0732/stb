# stb 图像编解码配置隔离分析：预览导入与离线导出能否在单进程内互不污染

分析对象：仓库内 `stb_image.h`（v2.34，7812 行，解码）与 `stb_image_write.h`（v1.19，1932 行，编码）。
结论先行：**在"每个调用方各占一个独立编译单元、各自 static 实例化、各自注入分配器"的接入方式下，两条链路的编译配置、运行时全局状态和内存所有权可以做到完全隔离；但只要共用同一个非 static 实例，行朝向、HDR/LDR 颜色变换等进程级开关就不存在按调用方隔离的能力（写侧甚至没有线程局部版本）。HDR 线性浮点范围无法通过 stb 自带 PNG 写入器表达，这是能力缺口而非配置问题，必须由业务决策另选格式或接受降阶。**

下文每条判断都标注源码位置，区分"库已有保证"与"需要额外改造/约束"。

---

## 1. 编译期配置：作用域是"实例化所在的那个编译单元"

### 1.1 stb 的头文件结构决定了配置只在实现单元生效

两个头文件是同构的两段式结构：

- `stb_image.h:131-132` 打开头文件保护 `STBI_INCLUDE_STB_IMAGE_H`，在 `stb_image.h:609` **就闭合**；而实现段从 `stb_image.h:611` 的 `#ifdef STB_IMAGE_IMPLEMENTATION` 开始，一直到文件末尾，**处于头文件保护之外**。
- `stb_image_write.h:172-173` 打开 `INCLUDE_STB_IMAGE_WRITE_H`，`stb_image_write.h:229` 闭合；实现段 `stb_image_write.h:231` 的 `#ifdef STB_IMAGE_WRITE_IMPLEMENTATION` 到 `1831` 行，同样在保护之外。

这带来两个直接后果（均已实测）：

1. 普通业务代码可以在任意多个头文件/源文件里 include 拿到声明，宏配置互不影响；只有定义了 `..._IMPLEMENTATION` 的那个 `.c` 才产出代码与静态状态。
2. **同一个编译单元内不能实例化两次**。实测在同一 TU 内重复 define `STB_IMAGE_IMPLEMENTATION` 并重复 include 会触发 `stbi__sse2_available` 的 redefinition 编译错误（`stb_image.h:810/821`）。因此"两份实现"在物理上必须落在两个不同的 `.c` 文件里，这正是本方案推荐的边界。

### 1.2 关键编译宏清单及其归属

解码侧（`stb_image.h`）：

| 宏 | 作用 | 源码位置 |
|---|---|---|
| `STBI_MALLOC / STBI_REALLOC / STBI_FREE` | 替换全部内部分配，三者必须全定义或全不定义，否则 `#error` | `729-741` |
| `STBI_REALLOC_SIZED` | 带旧尺寸的 realloc，默认转发到 `STBI_REALLOC` | `743-745` |
| `STBI_ASSERT` | 替换断言 | `661-664` |
| `STBI_NO_* / STBI_ONLY_*`（JPEG/PNG/BMP/PSD/TGA/GIF/HDR/PNM） | 裁剪解码器，`STBI_ONLY_*` 在实现段开头被翻译成一组 `STBI_NO_*` | `613-640` |
| `STBI_NO_LINEAR` | 移除整个 `stbi_loadf` 浮点家族 | 声明 `499-507`，实现 `1514` 等 |
| `STBI_NO_HDR` | 移除 Radiance HDR 解码及 `stbi_hdr_to_ldr_*` | 多处条件编译 |
| `STBI_NO_STDIO` | 移除文件名/FILE 接口，只留内存与回调 | `398-400`、`657-659` |
| `STBI_NO_THREAD_LOCALS` | 关闭线程局部，三个 `_thread` API 不再编译，flip/unpremultiply 回退到纯全局 | `683-699`、`1184-1198`、`5087-5112` |
| `STBI_MAX_DIMENSIONS` | 单边尺寸上限，默认 `1<<24` | `856-857` |
| `STBI_NO_SIMD / STBI_NEON / STBI_MINGW_ENABLE_SSE2` | SIMD 选择 | `276-285` 文档，`754` 起实现 |
| `STBI_NO_FAILURE_STRINGS / STBI_FAILURE_USERMSG` | 失败字符串 | `1038-1059` |
| `STB_IMAGE_STATIC` | 把 `STBIDEF` 变成 `static`，全部符号私有化到本 TU | `436-442` |

编码侧（`stb_image_write.h`）：

| 宏 | 作用 | 源码位置 |
|---|---|---|
| `STBIW_MALLOC / STBIW_REALLOC / STBIW_FREE` | 替换全部内部分配，同样强制全有或全无 | `253-265` |
| `STBIW_REALLOC_SIZED / STBIW_MEMMOVE / STBIW_ASSERT` | realloc/memmove/断言替换 | `267-280` |
| `STBIW_ZLIB_COMPRESS` | 自定义 zlib 压缩函数，**返回缓冲必须由 `STBIW_MALLOC` 分配**，因为 stb 内部用 `STBIW_FREE` 释放 | 文档 `29-33`，调用 `1074-1079`，释放点 `1390` |
| `STBIW_CRC32` | 自定义 CRC32 | `1204` 附近 |
| `STBI_WRITE_NO_STDIO` | 去掉 FILE 接口；**同时会移除 HDR 写**（HDR 依赖 stdio 格式化） | 文档 `83-85` |
| `STBIW_WINDOWS_UTF8` | Windows 文件名编码 | `329` 起 |
| `STB_IMAGE_WRITE_STATIC` | `STBIWDEF` 变 `static`，符号私有化 | `179-189`、`284-292` |

实测验证（`/tmp/stb-probe`）：在同一可执行文件里，一个 TU 用 `STB_IMAGE_STATIC` + 自定义 `STBI_MALLOC` 实例化解码器，另一个 TU 用 `STB_IMAGE_WRITE_STATIC` + 独立的 `STBIW_MALLOC` 实例化写入器，编译链接干净通过，两边各自的分配计数器独立累加（解码 3 次走 A 分配器，编码 4 次走 B 分配器），互不串号。反过来，两个**非 static** 的 `stb_image` 实现同时链接会直接报 `multiple definition of 'stbi_failure_reason' / 'stbi_image_free' / ...`。

**已有保证**：static 实例化是库官方支持的多实例手段，`docs/stb_howto.txt:61-70` 第 4 条明确写明它用于"在一个项目里多次使用本库而不冲突，尤其针对存在配置宏或全局状态的情形"。`tests/stb_static.c`、`tests/test_image.c` 等也都按此模式使用。

**需要的额外约束**：两个实例必须放在不同 `.c`，且每个 `.c` 在 include 之前把自己那套宏定义齐全；宏没有命名空间前缀以外的隔离，配错 TU 就会静默用错分配器（编译期 `#error` 只检查"全有/全无"，不检查"是不是你以为的那组"）。

---

## 2. 运行时状态：哪些是进程全局、哪些有线程局部版本

这是隔离问题的核心。stb 的运行时可调项不是参数传入的，而是写入隐藏的静态变量，解码/编码时再读回。

### 2.1 解码侧状态（`stb_image.h`）

| 状态变量 | 公共设置 API | 存储类别 | 线程局部版本 | 源码 |
|---|---|---|---|---|
| `stbi__vertically_flip_on_load_global` | `stbi_set_flip_vertically_on_load` | 普通 `static int` | **有**：`..._thread`，TLS 未设置时回退读全局 | `1177-1198` |
| `stbi__unpremultiply_on_load_global` | `stbi_set_unpremultiply_on_load` | 普通 `static int` | **有**：`..._thread` | `5074-5112` |
| `stbi__de_iphone_flag_global` | `stbi_convert_iphone_png_to_rgb` | 普通 `static int` | **有**：`..._thread` | 同上 |
| `stbi__l2h_gamma / stbi__l2h_scale`（LDR→HDR，默认 2.2 / 1.0） | `stbi_ldr_to_hdr_gamma / _scale` | 普通 `static float` | **无** | `1636-1639` |
| `stbi__h2l_gamma_i / stbi__h2l_scale_i`（HDR→LDR，默认 1/2.2 / 1.0） | `stbi_hdr_to_ldr_gamma / _scale` | 普通 `static float` | **无** | `1642-1645` |
| `stbi__g_failure_reason` | `stbi_failure_reason` | 带 `STBI_THREAD_LOCAL` 限定的全局（本身即 TLS） | 本身就是 TLS | `1027-1036` |

要点：

- 只有 flip、unpremultiply、iphone 转换这三个开关提供 `_thread` 变体；机制是 TLS 里加一个"已设置"标志位，未设置则回退到全局值（`1195-1197`、`5106-5111`）。
- **颜色变换四个 gamma/scale 变量没有任何线程局部形式**，也没有按调用传入的途径。预览链路若调用 `stbi_hdr_to_ldr_gamma()` 改默认值，同一实例上随后的导出探测解码就会读到新值。
- 定义 `STBI_NO_THREAD_LOCALS` 后，`STBI_THREAD_LOCAL` 宏整体不存在（`683-699`），三个 `_thread` API 根本不编译（实测 `nm` 无 thread 符号），所有状态退回纯进程全局。

### 2.2 编码侧状态（`stb_image_write.h`）

| 状态变量 | 公共设置方式 | 存储类别 | 线程局部版本 | 源码 |
|---|---|---|---|---|
| `stbi__flip_vertically_on_write` | `stbi_flip_vertically_on_write` | 普通 `static int` | **无** | `294-299` |
| `stbi_write_png_compression_level`（默认 8） | 直接写外部全局变量 | 非 static 全局（static 构建时为文件内 static） | 无 | `192-194`、`285-292` |
| `stbi_write_force_png_filter`（默认 -1） | 同上 | 同上 | 无 | 同上 |
| `stbi_write_tga_with_rle`（默认 1） | 同上 | 同上 | 无 | 同上 |

**整个 `stb_image_write.h` 没有任何 thread-local 代码（已 grep 确认）。** 写侧的行朝向是纯粹的进程级开关，且是在逐行编码时实时读取的（`stbiw__encode_png_line` 在 `1278-1279` 根据该标志决定取哪一行、stride 取正取负；HDR 写在 `940`、JPEG 写在 `1733/1771`、TGA/BMP 在 `551` 同样实时读取）。

### 2.3 隔离成立的条件与边界

- **static 双实例 + 独立 TU**：每个实例的上述变量都是该 TU 私有的 `static` 副本，预览 TU 调 `stbi_set_flip_vertically_on_load_thread(1)` 与导出 TU 的写侧 flip 物理上不是同一个变量。实测两个 TU 各自产出的 `stbi` 符号都是小写 `t`（local text），链接后互不解析到对方。这是**库已有保证**。
- **共用一个非 static 实例**：所有这些变量全进程只有一份。两个调用方只能靠"调用前临时设置、调用后恢复"串行使用，在线程并发下立即失效；写侧 flip 连 TLS 兜底都没有。此模式不满足"互不污染"，只能靠外部加锁串行化，属于**需要额外改造**（加锁封装）且牺牲并发。
- 即使 static 隔离，同一 TU 内若同时承载两类业务，颜色 gamma 全局仍会互相干扰——所以边界必须沿"调用方/TU"切，不能只沿"函数"切。

---

## 3. 像素处理顺序：配置实际作用在哪一条流水线的哪一步

### 3.1 8 位导入（预览链路：`stbi_load_from_memory` → `stbi__load_and_postprocess_8bit`）

调用链与处理顺序（`stb_image.h`）：

1. `stbi_load_from_memory`（`1484-1489`）建 context，进入 `stbi__load_and_postprocess_8bit`（`1318-1342`）。
2. `stbi__load_main`（`1200-1250`）按 magic 分派格式解码器；HDR 文件在这一层会被 `stbi__hdr_to_ldr` 当场降阶（`1237-1240`）。
3. 格式解码内部完成：反调色板、PNG 的 tRNS 透明合成（`5301-5307`）、iPhone CgBI 的 BGR→RGB 与去预乘（仅当 `stbi__de_iphone_flag` 置位且通道数 >2，`5308-5309`，实现 `5114-5155`；去预乘只在同时启用 RGB 转换时生效，文档 `343-345`）、通道数换算 `stbi__convert_format`（`1819` 起，纯通道复制/灰度加权，无颜色空间变换）。
4. 回到 postprocess：若源是 16 位，`stbi__convert_16_to_8` 直接取高字节（`1252-1271`，注释自承是近似缩放）。
5. **最后**才按 `stbi__vertically_flip_on_load` 做行翻转（`1336-1339`，实现 `1294-1316`，逐行 memcpy 交换，2KB 栈缓冲）。

预览要求的"朝向固定的 8 位非预乘图像"对应：`desired_channels=4` 固定 RGBA、用 `_thread` flip 固定朝向、用 `stbi_set_unpremultiply_on_load_thread(1)` + `stbi_convert_iphone_png_to_rgb_thread(1)` 处理 CgBI 预乘。注意普通 PNG 的 alpha 本来就是非预乘的，stb 不做任何 alpha 数学；去预乘只影响 CgBI 这一种输入。

### 3.2 浮点导入（导出链路：`stbi_loadf_from_memory` → `stbi__loadf_main`）

`1514-1531` 的分支逻辑：

- HDR 源（Radiance RGBE）：直接 `stbi__hdr_load`（`7013-7090`）输出 `float`，**不经过任何 gamma/scale**。RGBE→float 是查表 `ldexp` 解码（`6924-6949`），保留线性浮点范围；HDR 格式本身只有 RGB，alpha 通道由解码端补常数 1.0（`6947`）。之后只做 flip（`1372-1378`）。
- 非 HDR 源：先走完整 8 位流水线，再 `stbi__ldr_to_hdr`（`1922-1948`），用 `stbi__l2h_gamma/stbi__l2h_scale` 建 256 项 LUT 做 `pow(i/255, gamma)*scale` 提升，alpha 线性映射到 `/255`。

实测：手工构造的 2×1 HDR（RGBE 值 1,1,1,131 = 4.0 与 128,128,128,127 ≈ 0.25）经 `stbi_loadf` 得到 `4.0` 与 `0.251`，浮点范围原样保留；同一缓冲经 8 位路径（gamma=1, scale=1）得到 `255` 与 `64`，超过 1.0 的值在 `stbi__hdr_to_ldr`（`1953-1978`）被钳到 255（`1965-1966`）。

### 3.3 编码（导出链路写 PNG/HDR）

- PNG：`stbi_write_png_to_func`（`1419-1427`）→ `stbi_write_png_to_mem`（`1307-1400`）。顺序为：按写侧 flip 选行（`1278-1279`）→ 逐行滤波器（0-4，或强制模式）→ 内置 deflate 或 `STBIW_ZLIB_COMPRESS` → 拼 IHDR/IDAT/IEND。**IHDR 位深在 `1379` 硬编码写 8**，颜色类型由 comp 映射 `ctype[5]={-1,0,4,2,6}`（`1310`、`1380`），实测 comp 1/2/4 分别产出 color type 0/4/6。文档 `103-105` 明确："除平凡的通道复制外不做任何颜色空间转换，传入的字节值就是文件里的值。"
- HDR：`stbi_write_hdr_core`（`905-944`）把 float 经 `stbiw__linear_to_rgbe`（`747-803`）转成 8 位尾数 + 指数的 RGBE；文档 `121-123` 明确 **alpha 被丢弃、单色复制到三通道**；文件头写死 `-Y`（`907`），朝向再由 flip 标志调整。
- JPEG：`1663` 起，固定 YCbCr 变换（系数 `1738-1740`），alpha 被忽略（文档 `128`），8 位 baseline。

### 3.4 配置与流水线的对应关系小结

| 调用方关注的配置 | 实际作用点 | 作用的实例 |
|---|---|---|
| 行朝向（导入） | 解码最末尾的 `stbi__vertical_flip` | 仅解码实例，TLS 可按线程隔离 |
| 行朝向（导出） | 各编码器逐行取数时实时读 | 仅编码实例，**无 TLS** |
| 非预乘 / BGR→RGB | 仅 PNG 解码内 CgBI 分支 | 仅解码实例，TLS 可隔离 |
| HDR↔LDR gamma/scale | `stbi__hdr_to_ldr` / `stbi__ldr_to_hdr` 两个转换函数 | 仅解码实例，**纯全局无 TLS** |
| 通道数/位深 | `desired_channels` 是**每次调用的参数**，`convert_16_to_8` 等是固定行为 | 天然按调用隔离，无需配置 |
| PNG 压缩级/滤波器 | 编码时读全局变量 | 仅编码实例 |
| 分配器 | 所有 `stbi__malloc*` 与释放 | 编译期绑定到实例 |

---

## 4. 能力缺口：颜色范围与 PNG 表达能力无法满足的目标及损失阶段

这部分不是隔离问题，而是 stb 本身的表达边界，需要业务决策：

1. **HDR 线性浮点无法写成 PNG（最关键）。** `stbi_write_png_to_mem` 的 IHDR 位深硬编码 8（`1379`），没有 16 位 PNG、更没有浮点 PNG 的代码路径。若把 `float*` 强转当 `unsigned char*` 传入，会按字节重解释产生垃圾数据而不报错。损失阶段有两条可能路径：
   - 显式走 `stbi_load`（8 位）：在 `stbi__hdr_to_ldr`（`1953-1978`）阶段做 gamma 变换并钳制到 [0,255]，**>1.0 的高光全部截断为 255**，线性范围在解码当期即丢失。
   - 先用 `stbi_loadf` 保住 float，再自行量化成 8 位：损失推迟到业务自己的量化阶段，但 stb PNG 写入器仍只能落 8 位。
   - **业务决策点**：(a) 接受 8 位 PNG 降阶并书面确定 tone-mapping/钳制策略；(b) 需要 >8 位时改用 stb 的 `stbi_write_hdr`（RGBE，保留动态范围但只有 RGB、alpha 丢弃，且 RGBE 尾数只有 8 位，存在量化误差，见下条）；(c) 引入第三方 16 位 PNG 编码器（stb 读侧支持 16 位 PNG，`stbi__do_png` 的 `depth==16` 分支 `5345-5351`，但写侧没有对应物），这属于额外依赖改造。

2. **RGBE 自身的精度与通道损失。** `stbiw__linear_to_rgbe` 每通道尾数 1 字节、共享指数（`747-803`），动态范围大但每通道仅约 8 位精度；`<=1e-32`  snapping 为 0、`>=FLT_MAX` 钳到 FLT_MAX（`763-771`）是写死的。HDR 写还会丢 alpha（`752-756` 只取前 3 通道）。若导出要求保留 HDR alpha，stb 无格式可承载，需要业务改容器（EXR 等，超出 stb 能力）。

3. **16 位 PNG 读入后走 8 位接口的精度损失。** `stbi__convert_16_to_8` 取高字节（`1267`），不是四舍五入；要保留 16 位必须用 `stbi_load_16` 家族，而其输出同样无法经 stb 写回 16 位 PNG。

4. **颜色空间语义 stb 不管理。** 库不解析 ICC profile、cHRM/gAMA chunk（未知块按 ancillary 跳过，`5330-5334`），不做 sRGB/线性转换，所有 gamma 仅指 HDR↔LDR 那对开关。"线性浮点"的语义完全由调用方约定；预览侧若假定 sRGB、导出侧假定线性，需要在各自 wrapper 里写明并自行处理，stb 不提供保证。

5. **尺寸与 int 上限。** 公开 API 全面使用 `int`，解码缓冲受 INT_MAX 限制（文档 `198-204`），`STBI_MAX_DIMENSIONS` 默认 2²⁴（`856-857`），写侧校验 `x,y <= INT_MAX/4`（`419-428`）。超大图拒绝是安全特性而非缺陷，但服务化时需要把这个上限纳入业务配额。

---

## 5. 跨编译单元的分配与释放：所有权归属

### 5.1 库内已确定的配对关系

解码侧所有像素缓冲都经 `stbi__malloc*`（`1046-1126`，最终展开为 `STBI_MALLOC`）分配，公共释放函数 `stbi_image_free`（`1164-1167`）只做一件事：`STBI_FREE`。中间转换（`convert_format`、`ldr_to_hdr`、`hdr_to_ldr`、`convert_16_to_8`）都是"分配新块、释放旧块"（如 `1859`、`1946`、`1976`），失败路径也负责释放入参，因此返回给调用方的始终是单一、自洽的一块。

编码侧：`stbi_write_png_to_mem` 返回的 PNG 字节块由 `STBIW_MALLOC` 分配（`1366`），`stbi_write_png` / `stbi_write_png_to_func` 在内部用 `STBIW_FREE` 释放（`1414`、`1425`）；若业务直接调 `stbi_write_png_to_mem`，则必须自己用同一实例的 `STBIW_FREE` 释放。自定义 `STBIW_ZLIB_COMPRESS` 的返回块也由 stb 用 `STBIW_FREE` 释放（实测压缩回调返回的块在 `1390` 被配对释放，free 计数吻合），契约写在文档 `29-33`。

### 5.2 跨 TU 成立的边界（实测）

用带标记的自定义分配器实测（`/tmp/stb-probe/xfree`）：wrapper TU 内注入 pool 分配器并 static 实例化，只导出 `preview_decode/preview_release` 两个普通函数；app TU 完全看不到 stb 符号，拿到像素指针后只能调 `preview_release`，释放回到 wrapper TU 内的 `stbi_image_free → STBI_FREE → pool_free`，标记校验通过。这证明：

- **分配器宏是编译期绑定到实例的**，运行时不可替换、不可跨实例借用；
- 只要每个实例的"分配"与"释放"都发生在定义该宏的同一 TU 内，跨 TU 传递裸指针是安全的；
- 反模式是：app TU 用自己的 `free()` 释放 wrapper 给的指针。当两边都是 glibc malloc 时碰巧不炸，但一旦 wrapper 注入池/对齐/统计分配器就是未定义行为。库本身不阻止这种误用，**必须靠 wrapper 的头文件约定（只暴露 release 函数、不暴露 stb 原语）来强制**，属于接入纪律而非库保证。

### 5.3 两条链路各自的所有权规则建议

- 预览 TU：`stbi_load_from_memory` 返回的 `stbi_uc*` 所有权随指针移交调用方，调用方必须通过预览 wrapper 的 release（内部 `stbi_image_free`）归还；输入缓冲不被持有，解码结束即可复用。
- 导出 TU：优先用 `stbi_write_*_to_func` 回调式接口，输出直接流式进业务自己的缓冲，stb 内部分配全部自洽，业务不接触 stb 堆块；只有需要内存 PNG 时才用 `stbi_write_png_to_mem`，并约定用导出 wrapper 的 release 归还。
- 两个 TU 注入**不同的**分配器（如预览走带配额统计的池、导出走通用堆），static 隔离保证它们的 `STBI_FREE` 不会解析到对方，这是单进程内最强的所有权防火墙。

---

## 6. 推荐接入边界与结论

### 6.1 推荐架构（库能力内可实现，无需改 stb 源码）

```
preview_decode.c（编译单元 A）                export_encode.c（编译单元 B）
  #define STBI_MALLOC/REALLOC/FREE → 池A        #define STBIW_MALLOC/... → 堆B
  #define STB_IMAGE_STATIC                      #define STB_IMAGE_WRITE_STATIC
  #define STB_IMAGE_IMPLEMENTATION              #define STB_IMAGE_WRITE_IMPLEMENTATION
  #include "stb_image.h"                       #include "stb_image_write.h"
  仅导出 preview_decode/release 等              仅导出 export_png/export_hdr/release
       │                                            │
       └──── 业务像素缓冲（明确语义契约）◄───────────┘
```

- 预览侧固定语义在 wrapper 内一次性配置：`desired_channels=4`、`_thread` flip 固定行朝向、CgBI 去预乘 `_thread` 开关；输出契约写明 8 位、RGBA、非预乘、顶行起点（或底行，二选一固定）。用 `_thread` 版本使并发请求互不干扰。
- 导出侧 float 链路用 `stbi_loadf` 保线性范围；写 PNG 仅在业务接受 8 位降阶时使用，否则走 `stbi_write_hdr` 或引入外部 16 位 PNG 编码器。写侧 flip 无 TLS，**导出 TU 必须单线程使用或在 wrapper 内加互斥锁**（这是需要额外加的同步代码，stb 不提供）。
- 两 TU 之间只传 POD 像素缓冲 + 尺寸/步长/语义描述结构，不传任何 stb 内部指针；每块内存的释放函数与分配它的 TU 绑定。

### 6.2 隔离成立程度总评

| 维度 | static 双 TU 方案 | 单实例共享方案 |
|---|---|---|
| 编译配置（解码器裁剪、SIMD、stdio） | 完全隔离，各自条件编译 | 只有一份，无法分别配置 |
| 分配器 | 完全隔离，编译期绑定，实测独立计数 | 全进程一套，无法按链路分池 |
| 符号/全局状态 | 每个 TU 私有 static 副本，链接表为 local 符号 | 非 static 多实例直接链接失败；单实例全进程共享 |
| 行朝向 | 隔离；导入侧还可用 TLS 按线程 | 导入侧靠 TLS 可救，**写侧无 TLS，并发必污染** |
| gamma/scale 颜色变换 | 实例间隔离；同 TU 内仍为全局 | 纯进程全局，只能串行 set/reset |
| 内存所有权 | 随 TU 分配器天然配对，wrapper 强制 release 即可 | 跨链路 free 配对靠约定，易误用 |
| HDR→PNG 表达能力 | **两者都解决不了**，属库能力缺口 | 同左 |

**最终判断**：在"两个 static 实例 + 两个编译单元 + 两套分配器 + wrapper 收敛 API"的接入边界内，单进程隔离对配置、状态、所有权三个维度都成立，且每一条都有源码与实测支撑，不需要修改 stb。剩余的两个硬限制无法靠隔离解决：(1) stb PNG 写入器只有 8 位，HDR 线性范围落 PNG 必然在量化/钳制阶段损失，需要业务在"8 位 PNG 降阶 / RGBE HDR / 第三方 16 位编码器"之间做书面决策；(2) 写侧所有运行时开关（含 flip）无线程局部形式，并发导出需要 wrapper 层自行加锁或线程亲和调度。

---

## 附：实测记录（探针位于 /tmp/stb-probe，可复跑）

1. `probe.c`：同进程 static 解码实例（分配器 A）+ static 编码实例（分配器 B），PNG 编码再解码往返成功，A/B 分配计数独立（3 vs 4）。
2. `nonstatic/`：两个非 static `stb_image` 实现同链接 → `multiple definition` 链接错误，证明非 static 不能多实例。
3. `cross/`：两个 static 实例分处不同 TU，`nm` 显示 stbi 符号均为 local（`t`），链接干净。
4. `same/`：同一 TU 重复实例化 → redefinition 编译错误；印证实例边界必须沿 TU 切分。
5. `glob/state.c`：`_thread` flip 不动全局；gamma/scale、unpremultiply 无 TLS API。
6. `tls/`：定义 `STBI_NO_THREAD_LOCALS` 后 `_thread` 符号消失，全部回退进程全局。
7. `sem/sem.c`：HDR 经 `loadf` 保留 4.0/0.25 浮点；经 8 位路径钳到 255/64；PNG IHDR 实测 bitdepth=8、colortype=2；HDR 重编码 RGBE 保持范围。
8. `xfree/`：带标记池分配器跨 TU，wrapper 内配对释放成功，证明所有权边界可由 wrapper 强制。
9. `zlib/`：自定义 `STBIW_ZLIB_COMPRESS` 返回块由 stb 以 `STBIW_FREE` 配对释放（计数吻合）。
10. `comp/`：PNG comp 1/2/4 → color type 0/4/6，位深恒为 8。
