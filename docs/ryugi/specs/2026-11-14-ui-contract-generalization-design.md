# 设计：泛化契约层与测试层（2026-11-14）

来源：Ryugi 文档 `document/ui-layer-generalization`（native 路径 `.ryugi/artifacts/document/ui-layer-generalization/doc.xml`，会话内链接 http://localhost:27319/document/tLovyf7jZqWT56TUcIxFi）。Round 1 五项 + 设计审批共 6 个答案全部在该文档上提交，审批结果 = approve。

## 意图与动机

上一轮交付的 locked 契约、`modalDismiss`、headless 测试 blocks 9–12 解决了已发现的缺陷，但它们是点状解：测试逐控件手写（新控件 = 新 block = 重复），契约只下沉了一半（光标决策散布在调用点）。用户要求：层要**泛**（未来问题类被结构包住）、**不重复**（同一断言写一次）、**更底层**（契约由构造保证，不靠纪律）。

## 目标 / 非目标 / 反目标

- 目标：① 光标决策下沉到唯一决策点；② 全库状态矩阵测试（注册表驱动）；③ 架构契合度 lint 把"绕过契约"变成红灯。
- 非目标：不扩充其他问题类（token/像素/i18n lint 本轮不做）；不改视觉与交互设计；不碰 `apps/`、`web/`。
- 反目标：逐控件手写的测试并存（重复）；控件层之外残留光标/Esc 决策。

## 约束（用户定的硬规则）

- 可观察行为不变，**唯一例外**：文本输入在菜单层打开时变为不可交互（用户选定的新契约）。
- delegate 用 GLM-5.3-Flash（provider `magpie`，driver `claudeAgent`，option `thinking=high`）+ 独立 worktree，常规提交，不 push。
- 用户主 checkout 的未提交 WIP（geist 字号、icons/nanosvg、settings.cpp、apps/ 全部、main.cpp 新改动）不得触碰、不得提交。
- i18n 无新增键；GUI 应用不得启动验证。

## 代码勘察事实（修正过的设计输入）

- 光标手写点共约 13 处（不止文本框 4 处）：`views/models/model_row.hpp`、`views/host/hero_card.cpp`、`views/host/widgets.cpp`(TextInput)、`views/host/ip_menu.cpp`、`views/workbench/filmstrip_dock.cpp`×2、`views/workbench/inspector.cpp`×3、`views/workbench/stage_overlays.cpp`、`views/workbench/model_picker_modal.cpp`、`views/workbench.cpp` 等——以 `grep -rn SetMouseCursor desktop/src/views` 实时结果为准，全部收编。
- Esc 不只在弹窗：controls/ 内 3 处控件级 Esc（chips 清除、inputs 关 popup、buttons 取消倒计时）是正当语义。lint 规则 = "views 不得处理 Esc，一律走 `ctl::modalDismiss`；controls/ 内允许"。
- views 的裸 `InvisibleButton`（film 卡片、触发器、split 拖把等）是定制几何的正当用法，不禁用，只要求光标请求走原语。

## 决策

| 决策 | 谁定 |
|---|---|
| 范围：①+②+③ 全做 | 用户 |
| 菜单层打开 → 文本输入不可交互，钉进矩阵 | 用户 |
| 注册表 = 测试文件内表格，每控件一行；配套"组件必须登记"lint 规则 | 用户 |
| blocks 9–12 吸收进矩阵/参数化驱动，不并存 | 用户 |
| 未来问题类本轮不扩充 | 用户（留空） |
| lint 机制 = xmake 脚本目标跑 rg 模式 | 我的决定 |
| 执行 = 两波 delegate（Wave1 契约下沉 → Wave2 矩阵+lint 并行） | 我的决定 |
| ① 迁移全部 13 处光标点（含 HitKind 默认参数保现有调用点行为不变） | 我的决定 |
| Esc lint 规则定为"views 禁、controls 允许" | 我的决定（勘察修正） |

## ① 光标决策下沉

`desktop/src/ui/controls/primitives.hpp`：

- 新增 `enum class HitKind { click, text }`。
- 单一决策函数 `cursorFor(HitKind, bool enabled, bool locked)`：disabled → 无请求；locked → `NotAllowed`；click → `Hand`；text → `TextInput`。菜单层判定留在 `hit` 内部。
- `hit` 增加 `kind` 参数，默认 `click`，现有调用点逐点行为不变。
- 新增一行原语 `ctl::hoverCursor(bool hovered, HitKind)`，供 views 裸 InvisibleButton 处机械替换 `SetMouseCursor`（各自 hover 判定不动，只换调用）。
- `inputs.hpp` 的 qualityField / searchBox 走 text 路径，并加菜单层门控（不可交互、不请求光标）。

完成后 `SetMouseCursor` 只存在于 `desktop/src/ui/controls/`。

## ② 状态矩阵套件

`desktop/tests/test_gui_math_and_motion.cpp` 重构：控件注册表（每行：名称、draw lambda、HitKind、可锁定？）+ 通用驱动，每行 × {默认、disabled、locked、菜单层} × {外部、悬停、按下、点击} 断言标准不变量：

| 状态 | click 类 | text 类 | 共同断言 |
|---|---|---|---|
| 悬停 | Hand | TextInput | 悬停互斥 |
| locked | NotAllowed | NotAllowed | 零激活/零提交 |
| disabled | 无请求 | 无请求 | 零激活/零提交 |
| 菜单层 | 不可交互 | 不可交互（新钉） | allowWhileMenuOpen 白名单除外 |

特殊语义保留为参数化驱动：滚动条拖动（跳转/跟手/释放/钳制）、`modalDismiss`（味道 × 几何 × 排除矩形）。blocks 9–12 删除，覆盖只增不减。

## ③ 契合度 lint

新 xmake 目标 `test_ui_lint`（脚本目标，rg 扫 `desktop/src/`，PASS/FAIL 口径同现有测试）：

- R1：`SetMouseCursor` 只许出现在 `ui/controls/`
- R2：`ImGuiKey_Escape` 只许出现在 `ui/controls/`
- R3：views 不得手写 outside-click 关闭（`IsMouseClicked` 与 `!mouseIn` 同表达式）
- R4：controls/ 公开组件名必须登记进测试注册表

## 执行计划

1. Wave 1（delegate A）：①全部 + 菜单层门控；验证 = upix 构建 + 三测试 PASS + grep 证明 + 逐点平价清单。
2. Wave 2（delegate B、C 并行，文件不相交）：B = ②矩阵重构；C = ③lint 目标。都在 Wave 1 合入后的基线上。
3. 收尾：逐 diff 审查 → cherry-pick 合入 → 全量构建/测试/lint → 汇报。

## 验证与风险

- 平价保障：迁移前后 blocks 9–12 仍绿（headless 探针即为快照）；报告附逐站点光标 before/after 清单。
- 有意行为变化仅一处（菜单层 × 文本输入）。
- lint 假阳性走白名单 + 注释原因。
- 基线 = main（a5efd8b + 本 spec 提交）。
