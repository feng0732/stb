# TrueType 字形栅格化 Hinting 与边界诊断报告

**分析对象**：`stb_truetype.h`（当前工作区版本，git 分支 `task/336`，HEAD `6b5799b`）
**验收重点**：TrueType 字形栅格化的 hinting 边界、控制点舍入、小字号边界
**分析方法**：源码逐阶段走查 + 受控合成字体 + 真实字体（DejaVuSans.ttf、fonts-japanese-gothic.ttf）实测 + ASan/UBSan 动态验证
**复现工件**：`diag/` 目录（`diag1.c`…`diag7.c`、`diag_idot.c`、`make_synth_ttf.py`、`diag_synth.ttf`）

---

## 0. 结论摘要（先读）

1. **stb_truetype 不实现 TrueType hinting（字节码解释器）**。`glyf` 表中的 hinting instruction 长度被读出后仅用于跳过，指令体从不执行（`stb_truetype.h:1741-1742`）；全文件唯一的 hint 相关执行点是 CFF/Type2 路径里未实现的 `hintmask` 占位（`stb_truetype.h:2085-2086`，`// @TODO implement hinting`）。因此本报告把"网格拟合"严格限定为**库实际做的两件事**：轮廓几何的浮点缩放 + 位图边界盒的整数 floor/ceil 取整，以及扫描转换阶段的定点/浮点量化。文档在 `stb_truetype.h:235-238` 明确写道："Since the font is anti-aliased, **not hinted**…"。
2. 因为没有 hinting 把控制点吸附到像素网格，**小字号下轮廓的亚像素位置差异被位图取整和覆盖率量化直接放大**。实测 DejaVuSans 的 `i` 在 ppem≤5 时字形点（tittle）与竖杆合并为单列、二者间隙塌缩，ppem=6 时点仍可见但 alpha 从竖杆的 111 衰减到 15–62（原始字节证据，见 §6.1）；合成 6 funits 细笔画在旧光栅化器 v1 的 ppem=6/8 下整笔消失（coverage=0），而默认 v2 以低 alpha 保留（见 §6.3）。
3. **空轮廓有两条代码路径**，均保证不分配/不栅格化位图，但 advance 仍由 `hmtx` 正常给出（空格仍占位）；零轮廓字形在亚像素 shift 下会出现 `h=0, w=1` 的退化盒（见 §5.2）。
4. **负坐标与超出字形框的轮廓不被裁剪**：位图盒由字形自身 bbox（而非 `head` 字体框）算出，负 `xoff` 正常返回，越出 upem/head 框的轮廓照常栅格化；真正的裁剪只发生在用户提供的输出缓冲区边缘，由扫描转换器的 clip 分支完成，ASan 验证无越界写（见 §5.3、§5.4）。
5. **advance 与像素覆盖完全解耦**：advance 只来自 `hmtx` 表的整数设计单位经浮点缩放，从不参考轮廓或位图（`stb_truetype.h:2363-2373`）。负 scale 等非法输入无防护，会产生负宽位图盒（见 §7）。
6. **glyf 路径有字形索引上界检查，hmtx 路径没有**：越界 glyph index 在 glyf 侧安全返回空，但送入 `stbtt_GetGlyphHMetrics` 会触发堆越界读（ASan 实测），与文件头"NO SECURITY GUARANTEE"声明一致（见 §7.2）。

---

## 1. 管线总览与阶段切分

一次 `stbtt_MakeGlyphBitmap()` 调用经历以下阶段。**阶段 A–C 属轮廓几何，阶段 D–F 属网格拟合/扫描转换，hinting 在整个管线中不存在。**

```
glyf/CFF 表字节
  │  A. 字形定位与轮廓解析          stbtt__GetGlyfOffset / stbtt__GetGlyphShapeTT (1649, 1720)
  │     - 读 numberOfContours、endPtsOfContours、flags、(x,y) 增量
  │     - instruction 长度 ins 读出后跳过，不解释            (1741-1742)
  ▼
stbtt_vertex[]（整数设计单位，stbtt_vertex_type = short，851-856）
  │  B. 复合字形递归变换            stbtt__GetGlyphShapeTT compound 分支 (1858-1946)
  │     v' = M·v + t，仿射矩阵来自 ARG_/WE_HAVE_* flags
  ▼
  │  C. 曲线扁平化（几何，非 hinting） stbtt_Rasterize → stbtt_FlattenCurves (3810-3821, 3733)
  │     二次/三次贝塞尔 → 折线，容差 flatness=0.35px/scale
  ▼
stbtt__point[]（浮点折线，含缩放/shift）  stbtt__rasterize (3605)
  │  D. 边生成与排序               跳过水平边 (3636)；边坐标 = p·scale+shift (3644-3647)
  ▼
stbtt__edge[]（按 y0 排序）
  │  E. 网格拟合（实际存在的"拟合"） stbtt__rasterize_sorted_edges
  │     - 位图盒 floor/ceil 取整决定像素网格原点      (2845-2848)
  │     - v1: 10 位定点 1/1024 量化 + 垂直超采样 5/15  (2944-2967, 3611)
  │     - v2: 浮点梯形/三角形面积解析积分，无超采样    (3195-3507)
  ▼
  │  F. 像素覆盖输出               v2: alpha=|coverage|·255+0.5，clamp 255 (3485-3488)
  ▼
unsigned char 位图（8-bit 覆盖率，非零绕序填充）
```

并行的度量通路（与上图独立）：

```
hmtx 表 ── stbtt_GetGlyphHMetrics (2363) ──► advanceWidth/lsb（设计单位整数）
        ── 调用方自行 × scale ──► 像素 advance（不经过任何栅格化/取整）
```

---

## 2. 阶段 A：轮廓解析的源码证据（几何阶段）

### 2.1 字形定位与空轮廓判定

`stbtt__GetGlyfOffset`（`stb_truetype.h:1649-1667`）按 `indexToLocFormat` 从 `loca` 取 glyf 偏移，**loca 首尾偏移相等即长度为 0，返回 -1**：

```c
// stb_truetype.h:1658-1666
if (info->indexToLocFormat == 0) {
   g1 = info->glyf + ttUSHORT(...loca + glyph_index*2) * 2;
   g2 = info->glyf + ttUSHORT(...loca + glyph_index*2+2) * 2;
} else { /* 32-bit loca，同理 */ }
return g1==g2 ? -1 : g1;   // if length is 0, return -1
```

上界防护在同一函数：

```c
// stb_truetype.h:1655-1656
if (glyph_index >= info->numGlyphs) return -1; // glyph index out of range
if (info->indexToLocFormat >= 2)    return -1; // unknown index->glyph map format
```

`stbtt_IsGlyphEmpty`（`1692-1702`）对 glyf 字形读 `numberOfContours`，**==0 即空**；对 loca 长度为 0 的字形 `g<0` 直接返回 1。

### 2.2 Hinting 指令被跳过而非执行（关键证据）

简单字形解析 `stbtt__GetGlyphShapeTT`（`1720` 起）中，instruction 流的唯一用途是计算点数据的起始偏移：

```c
// stb_truetype.h:1740-1742
endPtsOfContours = (data + g + 10);
ins = ttUSHORT(data + g + 10 + numberOfContours * 2);   // instructionLength
points = data + g + 10 + numberOfContours*2 + 2 + ins;  // 直接越过 ins 字节
```

`ins` 之后再无引用——**没有任何字节码取指、栈机或网格对齐操作**。全文件 grep `hint` 仅命中：

| 位置 | 内容 | 性质 |
|---|---|---|
| `:23` | `// hinting? (no longer patented)` | 待办注释 |
| `:237` | `"anti-aliased, not hinted"` | 文档声明 |
| `:2085-2086` | `// @TODO implement hinting` / `case 0x13: // hintmask` | CFF 路径占位，无操作 |

控制点坐标以**有符号增量**还原（`1773-1802`），全程整数设计单位，不做任何像素对齐：

```c
// stb_truetype.h:1777-1785（x 方向，y 同构）
stbtt_int16 dx = *points++;
x += (flags & 16) ? dx : -dx;
...
vertices[off+i].x = (stbtt_int16) x;   // 设计单位，未缩放、未取整到网格
```

离曲线控制点的处理是纯几何插值（相邻两个 off-curve 点插入中点，`1843-1844`），与 hinting 无关。

### 2.3 复合字形

`numberOfContours < 0` 进入复合分支（`1858-1946`）。组件变换为 `v' = M·v + t`（`1924-1928`），缩放系数 2.14 定点 `/16384.0f`（`1887`）。`SCALED_COMPONENT_OFFSET`（flag bit 11）的处理在 `1907-1914`，注释明确说明线性部分不得二次缩放。复合字形递归调用 `stbtt_GetGlyphShape`（`1917`）展开为普通顶点流，之后与简单字形走完全相同的路径——**同样没有 hinting 环节**。实测 DejaVuSans `É (U+00C9)` 展开为 18 顶点/2 轮廓，`Ẃ (U+1E82)` 为 19 顶点/2 轮廓（`diag4` 输出）。

---

## 3. 阶段 B/C：缩放与曲线扁平化（几何 → 网格的边界）

### 3.1 缩放因子（ppem 的定义）

```c
// stb_truetype.h:2779-2783
STBTT_DEF float stbtt_ScaleForMappingEmToPixels(const stbtt_fontinfo *info, float pixels) {
   int unitsPerEm = ttUSHORT(info->data + info->head + 18);
   return pixels / unitsPerEm;
}
// stb_truetype.h:2767-2771  高度口径
return (float) height / (ascent - descent);   // hhea 单位
```

设计单位 → 像素的映射即简单乘法，**无网格吸附项**：

```
x_px = x_font · scale_x + shift_x          （stb_truetype.h:3644）
y_px = (y_font · ±scale_y + shift_y) · vsubsample   （3645，v2 下 vsubsample=1）
```

### 3.2 扁平化容差

公开入口固定传 `flatness_in_pixels = 0.35f`（`3861`、`3887`）。转换回设计单位：

```c
// stb_truetype.h:3812-3815
float scale = scale_x > scale_y ? scale_y : scale_x;
windings = stbtt_FlattenCurves(vertices, num_verts,
                               flatness_in_pixels / scale, ...);
```

二次曲线递归判据（`3670-3688`）：

```
midpoint  m = (P0 + 2P1 + P2)/4
chord-mid c = (P0 + P2)/2
误差向量 d = c - m
若 |d|² > (0.35/scale)²  则二分递归（深度上限 n>16，即单曲线最多 65536 段）
```

**边界含义**：容差在设计单位空间随 `1/scale` 放大。ppem 越小，`0.35/scale` 对应的设计单位越大，曲线越早被判定"足够平"而停止细分。例如 upem=2048、ppem=8 时 `scale=0.003906`，容差 ≈ 89.6 funits——小于该尺度的曲线起伏在折线上直接消失。这是小字号轮廓差异的第一个几何来源（非 hinting，而是 LOD 退化）。

---

## 4. 阶段 D/E：边生成与实际存在的"网格拟合"

### 4.1 位图盒的整数取整（控制点/边界舍入的核心）

```c
// stb_truetype.h:2845-2848
if (ix0) *ix0 = STBTT_ifloor( x0 * scale_x + shift_x);
if (iy0) *iy0 = STBTT_ifloor(-y1 * scale_y + shift_y);
if (ix1) *ix1 = STBTT_iceil ( x1 * scale_x + shift_x);
if (iy1) *iy1 = STBTT_iceil (-y0 * scale_y + shift_y);
```

其中 `STBTT_ifloor/iceil` 默认真实 floor/ceil（`444-447`），注意 y 轴因屏幕坐标翻转而交换 y0/y1 并取负。**这是全管线中唯一把连续几何吸附到整数像素网格的操作**，等价于 TrueType hinting 想做但本库不做的"边界对齐"的退化版本。状态转移：

```
浮点轮廓盒 (fx0,fy0,fx1,fy1)
        │  ix0=⌊fx0⌋  iy0=⌊-fy1⌋  ix1=⌈fx1⌉  iy1=⌈-fy0⌉
        ▼
整数位图盒，宽 w = ⌈fx1⌉ − ⌊fx0⌋，高 h 同理
```

**舍入放大效应的形式化**：设真实几何宽 `W = fx1−fx0`，则像素宽满足
`w − 1 < W ≤ w`（floor/ceil 夹逼）。当 `W ≪ 1`（小字号细笔画）时，`w` 在 0、1、2 之间跳变，相对误差可达 100%。`shift_x` 扫过一个像素周期时，`⌊fx0+shift⌋`/`⌈fx1+shift⌉` 的跳变点即亚像素不连续点（实测见 §6.2）。

### 4.2 水平边剔除

```c
// stb_truetype.h:3635-3637
// skip the edge if horizontal
if (p[j].y == p[k].y) continue;
```

扫描转换只处理非水平边，水平边界由相邻非水平边的交点隐式闭合。小字号 em-dash 这类全水平轮廓（DejaVu U+2014 glyf 高仅 144 funits）在 ppem=5 时高度被 floor/ceil 压到 1 像素（`diag7`：wh=(5,1)），覆盖率完全由两条近水平边的梯形面积决定。

### 4.3 两套光栅化器的量化差异（默认 v2，可回退 v1）

`STBTT_RASTERIZER_VERSION` 默认 2（`1138-1139`）。

**v1 — 10 位定点 + 垂直超采样**：

```c
// stb_truetype.h:2944-2962
#define STBTT_FIXSHIFT 10
#define STBTT_FIX (1 << STBTT_FIXSHIFT)                 // 1024
z->dx = STBTT_ifloor(STBTT_FIX * dxdy);                // 斜率向零取整
z->x  = STBTT_ifloor(STBTT_FIX * e->x0 + ...);         // 截距定点化
// stb_truetype.h:3611
int vsubsample = result->h < 8 ? 15 : 5;               // 小字号反而超采样更密
// stb_truetype.h:3042
int max_weight = (255 / vsubsample);                   // 15→17, 5→51
```

覆盖累加为整数权值（`3014-3027`），单像素部分覆盖 `(x1−x0)·max_weight >> 10`。量化粒度 1/1024 px；**当细笔画的定点宽度在某扫描行小于一个量化步且与像素边界错位时，`i==j` 分支算出的权值四舍五入为 0，整笔在该尺寸消失**（实测 §6.3）。

**v2 — 浮点解析面积，无超采样**：

每条边在像素盒内被裁成梯形/三角形，面积解析累加（`3195-3409`），最终：

```c
// stb_truetype.h:3483-3488
sum += scanline2[i];
k = scanline[i] + sum;
k = (float) STBTT_fabs(k)*255 + 0.5f;   // 非零绕序 + 半整数舍入
m = (int) k;
if (m > 255) m = 255;                    // 重叠形状过覆盖时钳制
```

v2 不做定点斜率取整，亚像素细笔画以低但非零的 alpha 保留。文件头 `135-142` 说明 v2 在**多形状重叠时会高估覆盖率**（过覆盖由 clamp 兜底），v1 可 `#define STBTT_RASTERIZER_VERSION 1` 回退。

### 4.4 非零绕序与裁剪

v1 `stbtt__fill_active_edges`（`2995-3035`）维护绕序数 `w`，归零区间填充；越界像素由 `i < len && j >= 0`（`3011`）及 clip 分支（`3016-3024`）处理，注释 `2992-2994` 明确这是为"字形 bbox 错误或用户位图过小"准备的。

v2 的慢路径 clip 分支在 `3345-3405`，注释 `3346-3352` 说明外推到 bbox 外的边会落到这里。首行扫描线还有针对亚像素 fp 误差的钳制：

```c
// stb_truetype.h:3459-3465
if (j == 0 && off_y != 0) {
   if (z->ey < scan_y_top) { // subpixel positioning ... fp rounding error
      z->ey = scan_y_top;
   }
}
```

---

## 5. 四类边界条件的源码推导与实测

### 5.1 不同 ppem

**状态转移**：ppem 只改变 `scale = ppem/upem` 一个浮点量；轮廓顶点数不变，折线分段数（扁平化）、位图盒 floor/ceil、覆盖量化全部随 scale 非线性变化。

实测合成字体 hairline（设计宽 6 funits，upem=1000），几何像素宽 `w_px = 6·ppem/1000`（`diag2_asan`）：

| ppem | 几何笔画宽 (px) | v2 位图宽 | v2 maxAlpha | v1 非零像素 |
|---|---|---|---|---|
| 4 | 0.024 | 1 | 6 | 0（消失）|
| 6 | 0.036 | 1 | 9 | **0（消失）** |
| 8 | 0.048 | 1 | 12 | **0（消失）** |
| 10 | 0.060 | 1 | 15 | 7 |
| 36 | 0.216 | 1 | 55 | 26 |
| 38 | 0.228 | **2**（跨像素边界跳变）| 51 | 54 |
| 48 | 0.288 | 2 | 51 | 68 |

v2 的 alpha 与几何宽度近似线性（ppem=10 时 0.06px → alpha≈15 = 0.06·255），证明 v2 是面积积分；v1 在 ppem≤8 因定点量化整笔丢失。

### 5.2 空轮廓（两种编码）

| 编码 | 源码判据 | GetGlyphBox | 位图盒 | 位图分配 | advance |
|---|---|---|---|---|---|
| loca 零长度（合成 glyph 1 / DejaVu 空格 glyph 3）| `g1==g2 → -1`（1666）| 返回 0（1677）| 全 0（2837-2842）| 跳过（`if (gbm.w && gbm.h)` 3856）| 正常（hmtx）|
| glyf 头 numberOfContours=0（合成 glyph 2）| `==0 → empty`（1701）| 成功，bbox=(0,0,0,0)| shift=0 时全 0 | 跳过 | 正常（hmtx）|

实测（`diag1`，两字体一致）：所有 ppem 下 `wh=(0,0)`、不产出像素，但 `scaledAdv` 随 ppem 线性增长（DejaVu 空格 adv=651，ppem=12 → 3.814px）。**即空字形不占像素但占排版宽度**。

退化边界：零轮廓字形在 `shift_x ≥ 0.1` 时，`⌈0+shift⌉=1` 而 `⌊0+shift⌋=0`，位图盒变为 `[0,0,1,0]`，即 `w=1, h=0`（`diag1` glyph E 输出）——盒非空但高度为 0，仍被 `gbm.w && gbm.h` 拦截不分配。这是 floor/ceil 取整在零测集输入上的固有产物。

### 5.3 负坐标

合成 glyph 3（`A`）轮廓 x∈[−250,−50]，完全位于原点左侧，`lsb=−250`。源码对坐标符号无任何特殊处理：floor/ceil 原生支持负数（`2845-2848`），边生成的 `off_x` 偏移（`2980` `z->fx -= off_x`）把负原点平移进位图。实测：

| ppem | xoff（应为负）| scaledLsb | 位图 |
|---|---|---|---|
| 6 | −2 | −1.500 | 2×3，正常覆盖 |
| 12 | −3 | −3.000 | 3×5 |
| 24 | −6 | −6.000 | 5×10 |

调用方必须把位图按负 `xoff` 摆放在笔形原点左侧，否则字形会画到错误位置——库不校验也不纠正。

### 5.4 超出字形框（head bbox / upem）

合成 glyph 4（`B`）轮廓 x∈[−350,1250]、y∈[−150,1100]，而 `head` bbox 仅 (0,−200)-(1000,800)、upem=1000。**位图盒取自字形 glyf bbox 而非 head 框**（`GetGlyphBox` 直接读 glyf 偏移 +2..+9，`1679-1682`），因此越界部分完整保留：ppem=12 得 20×16 位图，coverage=73440，四边均有 AA 像素（`diag1` 位图可见边缘 `.`/`o` 过渡）。

输出缓冲区小于位图盒时（`diag2_asan`，给 1/2 尺寸缓冲，ppem=8/16/32）：扫描转换器 clip 分支丢弃盒外像素，**ASan+UBSan 全程无报错、无越界写**。注意这是"安全但静默截断"，库不返回错误码。

---

## 6. 小字号网格拟合放大效应（验收重点）

### 6.1 真实字体小字号退化：DejaVuSans `i`（间隙塌缩与 alpha 衰减，非硬脱落）

`i`（glyf 盒 193,0–377,1556，upem=2048）由两个独立轮廓组成（`stbtt_GetGlyphShape` 实测顶点）：竖杆 y∈[0,1120]、字形点 y∈[1323,1556]，设计单位间隙 = 1323−1120 = 203 funits。以 v2 默认光栅化器逐 ppem 打印**原始 alpha 字节**（非 ASCII 近似，探针固化于 `diag/diag_idot.c`，结果可由 §8 命令复现）：

```
ppem=5  wh=1x4，仅 1 列，4 行 alpha = [65, 84, 115, 115]
ppem=6  wh=2x5，各行 alpha：
        y=-5: [62, 15]   ← 点（顶部）
        y=-4: [45, 11]   ← 点
        y=-3: [111,27]   ← 竖杆
        y=-2: [111,27]
        y=-1: [111,27]
ppem=8  顶行 alpha=[5,9]（点仍非零），竖杆行 [63,121]
```

两个可量化的退化现象：

1. **间隙塌缩（拓扑级）**：间隙像素高 = 203·scale。ppem=5 时 = 203·5/2048 ≈ 0.496px，小于一个像素行，floor/ceil 后点与杆之间没有任何零 alpha 行——两个设计上独立的轮廓在 bit 图上合并为连续单列（wh=1×4）。ppem=6 时间隙 ≈0.595px，位图高 5 行，点占顶 2 行、杆占底 3 行，结构可分但仍无全空行。
2. **点的 alpha 衰减（覆盖率级）**：ppem=6 竖杆主列 alpha=111，点主列仅 62→45，点次列 15→11；同一 ppem 下点的最大亮度只有竖杆的 ~56%。点设计宽 184 funits 缩放到 0.54px，面积积分后落在两列上被稀释。

**重要澄清**：`i` 的点在 v1 与 v2 下都**没有硬脱落**——v1 ppem=6 顶行仍有 alpha=[56,8]，ppem=4 顶行 alpha=6。本库中经实测确认的硬脱落只有合成 6-funits 细笔在 v1 ppem≤8 的情形（§6.3）。`diag1` 用三档 ASCII（`.`/`o`/`@`，阈值 85/170）渲染时，低 alpha 的点显示为 `o`，阅读时易误判，因此本节一律以原始字节为准。

**根因链不变**：无 hinting 网格吸附 → 亚像素定位完全由浮点缩放决定 → floor/ceil 盒使亚像素间隙塌缩、面积量化使小特征 alpha 衰减。若有 TrueType hinting，指令本可在该 ppem 把点强制对齐到完整像素中心并保证点-杆最小像素间隙。

### 6.2 亚像素 shift 的不连续性

同一字形 ppem=12，`shift_x` 从 0.0 扫到 1.0（`diag1`）：

- 合成负坐标字形：shift=0.0–0.6 盒宽 3，shift=0.7 起 `⌈x1+shift⌉` 跳变，盒宽变 4，非零像素 15→20；coverage 在 ±0.3% 内抖动（面积守恒）但像素分布突变。
- DejaVu `A`：shift=0.9 时盒宽 9→10 跳变。
- 越界字形 `B`：shift=0.1 即触发盒宽 20→21。

**覆盖率（积分量）基本守恒，像素拓扑（离散量）在 shift 阈值处跳变**——这正是"网格拟合放大轮廓边界差异"的可量化表述：亚像素动画中相邻帧可能出现整列像素的增删。

### 6.3 v1/v2 光栅化器的小字号分歧

同一 hairline 输入（§5.1 表），v1 在 ppem=4/6/8 `nz=0`（字形不可见），v2 全程保留。机制：v1 边斜率 `STBTT_ifloor(1024·dxdy)`（`2957-2959`）向零取整，近竖直细边在超采样扫描行上的 x 跨度量化为 0，`fill_active_edges` 的 `(x1−x0)·max_weight>>10` 恒为 0；v2 用浮点 `fdx/fdy`（`2977-2979`）做面积积分，无此零点。默认配置（v2）下用户不会遇到该脱落，但任何定义 `STBTT_RASTERIZER_VERSION 1` 的工程在小字号会复现。

### 6.4 垂直超采样的小字号反转

v1 中 `vsubsample = result->h < 8 ? 15 : 5`（`3611`）：**位图高度小于 8 像素（即小字号）时垂直超采样反而加密到 15 档**，`max_weight=255/15=17`，单档权值更粗。这是用垂直分辨率换 AA 质量的设计，但与 10 位定点 x 量化叠加后，小字号的横向量化误差没有任何补偿机制。v2 固定 `vsubsample=1`（`3613`），不适用此机制。

---

## 7. advance、非法输入与索引边界

### 7.1 advance 与覆盖解耦

```c
// stb_truetype.h:2363-2373
numOfLongHorMetrics = ttUSHORT(info->data+info->hhea + 34);
if (glyph_index < numOfLongHorMetrics) {
   *advanceWidth    = ttSHORT(info->data + info->hmtx + 4*glyph_index);
   *leftSideBearing = ttSHORT(info->data + info->hmtx + 4*glyph_index + 2);
} else { /* 等宽字体尾部：复用最后一条 long metric + 独立 lsb 数组 */ }
```

advance 是设计单位整数，像素值由调用方 `scale * advance` 得到（烘焙 API 在 `3964` 同样浮点直乘，**无 round**；打包 quad API 才在 `3979-3980` 做 `+0.5f` 定位舍入，但那是四边形摆放而非 advance 本身）。因此：空轮廓 advance 非零（§5.2）、轮廓越界 advance 不变、hinting 若存在本可修改的 advance 对齐在本库中不存在。

### 7.2 索引上界：glyf 有防护，hmtx 无防护（ASan 实证）

- glyf 侧：`stbtt__GetGlyfOffset` 的 `glyph_index >= numGlyphs → -1`（1655）使 `IsGlyphEmpty/GetGlyphBox/GetGlyphShape` 对 9999、INT_MAX 均安全返回空（`diag5_asan` 两字体均无报错）。
- hmtx 侧：`stbtt_GetGlyphHMetrics` 仅比较 `numOfLongHorMetrics`（2366），**不比较 numGlyphs，也不检查负索引**。ASan 实测：
  - glyph=9999 → `heap-buffer-overflow READ @ stb_truetype.h:2371`（越界 lsb 读）；
  - glyph=−5 → 同样越界读（`ttSHORT @ 1307`）；
  - INT_MAX 还先触发 UBSan `signed integer overflow: ... * 2`（`4*glyph_index` 溢出）。

这与文件头 `6-8` 的声明一致：`NO SECURITY GUARANTEE -- DO NOT USE THIS ON UNTRUSTED FONT FILES` / `does no range checking of the offsets found in the file`。结论：**glyph index 必须由调用方保证在 `[0, numGlyphs)` 内**，`stbtt_FindGlyphIndex` 的返回值（含 0/.notdef）天然安全，直接使用外部整数索引则不安全。

### 7.3 零/负 scale

`stbtt_GetGlyphBitmapSubpixel` 的显式防护（`3835-3842`）：双零 → 释放顶点返回 NULL；单零 → 用另一轴替代。实测 `scale=(0,0)` 返回 `NULL, w=0,h=0`；`(0, 0.03)` 正常出图。但**负 scale 无防护**：`scale_x=−sc` 时位图盒 `w = ⌈fx1⌉−⌊fx0⌋` 变为负数（实测 w=−5/−8），下游 `malloc(w*h)` 与栅格化行为未定义。负 scale 属调用方契约违反，库不诊断。

---

## 8. 可复核的字体输入组合（验收复现清单）

### 8.1 合成字体（坐标完全可审计）

生成：`python3 -I diag/make_synth_ttf.py diag/diag_synth.ttf`（556 字节，纯 stdlib；upem=1000，6 个字形，cmap format 4）。

| 输入组合 | 字形 | 设计坐标/属性 | 预期可观测边界 |
|---|---|---|---|
| `diag_synth.ttf`, U+0044, ppem 6–48 | 1，loca 零长度 | 无轮廓，adv=500 | 位图恒 0×0，scaledAdv=3..24（§5.2）|
| `diag_synth.ttf`, U+0045, shift_x=0.1..0.9 | 2，contours=0 | 零 bbox | 盒退化 w=1,h=0，不分配（§5.2）|
| `diag_synth.ttf`, U+0041, ppem 6/12/24 | 3 | x∈[−250,−50]，lsb=−250 | xoff=−2/−3/−6，负坐标正常栅格化（§5.3）|
| `diag_synth.ttf`, U+0042, ppem 8/16/32 | 4 | x∈[−350,1250]，越 head 框与 upem | 13×11/26×21/52×41 全尺寸出图；半尺寸缓冲 ASan 安全截断（§5.4）|
| `diag_synth.ttf`, U+0043, ppem 4..48 | 5 | 6 funits 细笔 | v2 alpha 线性、ppem=38 列数跳变；v1 ppem≤8 整笔消失（§5.1/6.3）|
| `diag_synth.ttf`, glyph index 9999 / INT_MAX | — | 越界 | glyf API 安全返空；HMetrics ASan 堆越界（§7.2）|

构建与运行（在 `diag/` 目录）：

```bash
gcc -O2 -I.. -o diag1 diag1.c -lm
./diag1 diag_synth.ttf 0x41 0x42 0x43 0x44 0x45
gcc -O1 -g -fsanitize=address,undefined -I.. -o diag2_asan diag2.c -lm
./diag2_asan diag_synth.ttf
gcc -O2 -DSTBTT_RASTERIZER_VERSION=1 -I.. -o diag1_v1 diag1.c -lm   # v1 对照
./diag1_v1 diag_synth.ttf 0x43
# 原始 alpha 字节探针（§6.1 的数据来源），分别构建两版光栅化器
gcc -O2 -I.. -o diag_idot diag_idot.c -lm
./diag_idot /usr/share/fonts/truetype/dejavu/DejaVuSans.ttf 5 8
gcc -O2 -DSTBTT_RASTERIZER_VERSION=1 -I.. -o diag_idot_v1 diag_idot.c -lm
./diag_idot_v1 /usr/share/fonts/truetype/dejavu/DejaVuSans.ttf 5 8
# DejaVu 标点/细笔小字号退化探针（§4.2、§8.2 的数据来源）
gcc -O2 -I.. -o diag7 diag7.c -lm
./diag7 /usr/share/fonts/truetype/dejavu/DejaVuSans.ttf
```

### 8.2 真实字体（系统自带，路径固定）

| 输入组合 | 复核点 |
|---|---|
| `/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf`（upem=2048），U+0069 `i`，ppem=5/6/8 | ppem≤5 点杆合并单列、间隙塌缩；ppem=6 点 alpha 衰减至 15–62（§6.1，原始字节）|
| 同字体 U+0020 空格，任意 ppem | 空位图 + 非零 advance=651·scale（§5.2）|
| 同字体 U+007C `\|`，ppem=7→8 | 位图宽 2→1 的亚像素跳变（diag7）|
| 同字体 U+2014 em-dash，ppem=5 | 144 funits 高度压成 1 像素行（§4.2）|
| 同字体 U+00C9/U+1E82 复合字形 | 组件递归展开顶点统计（§2.3，diag4）|
| `/usr/share/fonts/truetype/fonts-japanese-gothic.ttf`，U+4E2D `中` | 大字符集复合/多轮廓路径（g=2735，27 顶点）|
| 两字体，缺失码位（DejaVu U+4E2D、合成字体 U+2603）| cmap 回退 glyph 0/.notdef，不返回错误 |

---

## 9. 关键公式与状态转移索引（便于复核）

| 量 | 公式/转移 | 源码行 |
|---|---|---|
| em 缩放 | `scale = ppem / unitsPerEm` | 2779-2783 |
| 边坐标 | `x_px = x·scale_x + shift_x`；`y_px = (±y·scale_y+shift_y)·vsub` | 3644-3647 |
| 位图盒 | `ix0=⌊x0·sx+shx⌋ iy0=⌊−y1·sy+shy⌋ ix1=⌈x1·sx+shx⌉ iy1=⌈−y0·sy+shy⌉` | 2845-2848 |
| 盒宽夹逼 | `w−1 < (x1−x0)·sx ≤ w`，`w=ix1−ix0` | 2845-2848 推导 |
| 扁平化 | 递归 iff `‖(P0+P2)/2 − (P0+2P1+P2)/4‖² > (0.35/scale)²`，深度 ≤16 | 3670-3688, 3815 |
| v1 定点 | `dx=⌊1024·dxdy⌋`，`vsub = h<8 ? 15 : 5`，`max_weight=255/vsub` | 2957-2961, 3611, 3042 |
| v2 覆盖 | `alpha = clamp( (int)(|scanline+prefixSum|·255 + 0.5), 0, 255)` | 3483-3488 |
| 空字形 | `loca[i]==loca[i+1] ⇒ g=−1 ⇒ 空`；或 `numberOfContours==0` | 1666, 1701 |
| 像素 advance | `adv_px = hmtx.advanceWidth · scale`（无取整）| 2367, 3964 |
| 索引防护 | glyf：`gid >= numGlyphs ⇒ −1`；hmtx：**无 numGlyphs 检查** | 1655 vs 2366 |

---

## 10. 总体结论

1. **"hinting 边界"在本库的准确含义**：没有字节码 hinting 阶段，网格拟合仅由位图盒 floor/ceil（`2845-2848`）与扫描转换器量化（v1 定点 1/1024、v2 浮点面积）构成。轮廓几何阶段（解析、复合变换、扁平化）输出的浮点坐标不经任何像素对齐直接进入该拟合，因此小字号下轮廓的亚像素差异被两个离散化环节放大，表现为特征间隙塌缩与 alpha 衰减（DejaVu `i` 点 ppem≤5 合并、ppem=6 点 alpha 降至 15–62）、像素列跳变（shift 扫频、hairline ppem=38）和 v1 下 6-funits 细笔整笔硬脱落（ppem≤8）。
2. **像素覆盖与 advance 是两条独立通路**：覆盖由轮廓几何 + 扫描转换决定，advance 由 hmtx 整数表直乘 scale 决定；空轮廓、越界轮廓均不影响 advance，任何 ppem 下排版宽度连续而位图离散。
3. **边界处理整体安全但有明确禁区**：负坐标、越 head/upem 框轮廓、空轮廓、亚像素 shift、过小输出缓冲均有确定且经 ASan 验证的行为（负偏移返回、clip 截断、零尺寸跳过）；禁区是负 scale（负宽盒）与未经校验的 glyph index（hmtx 越界读），二者均属调用方契约，库按文件头声明不提供防护。
4. **默认 v2 光栅化器显著改善小字号鲁棒性**：浮点面积积分避免了 v1 定点量化的细笔画零点，但代价是重叠形状过覆盖（clamp 兜底）。验收小字号 hinting 边界时必须区分这两个编译期版本，结论不可互换。

*所有数值结论均可由 `diag/` 下程序配合本报告 §8 的输入组合重新生成；源码行号对应工作区 `stb_truetype.h` 当前 HEAD。*
