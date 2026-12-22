**简体中文** | [English](README.md)

# Maya-HelperPool

> **给 748B 级 MoE 模型做一个便宜的大容量显存池：1 张 Ampere 主卡 + N 张二手 Tesla P40 24G。**
> 基于 [Project Maya](https://github.com/mw00/project-maya) `v1.2.19` 的非官方社区 Fork（`helperpool-v1.0.0`），把 `maya-ds4` 从“最多 1 张辅助卡”改造成可横向扩展的 **N 卡多辅助专家池**。MIT License；与 Project Maya 作者无隶属或背书关系。

本机（`192.168.1.201`）实测：`DeepSeek-V4.1-Flash-1214 UD-IQ3_S`（748B MoE，1M context，Vision，DSpark）在 **RTX 3080 20G + 2× Tesla P40 24G** 上达到 **35–36 tok/s greedy Decode**（默认 `temperature=1.0` 下约 32 tok/s）；2K Prefill ~325 tok/s、8K 冷 Prefill ~780 tok/s（TTFT ~10.5 s）、200K suffix ~325 tok/s；GPU 显存专家命中 **54%–61%**；全程 0 Xid / 0 OOM。下面是完整的前因后果、实测数据、上限分析、调参记录与用法。

**目录**：1. 缘起 · 2. 实验 0/1/2 张 P40 · 3. 理论上限与下限 · 4. 调优史 · 5. 定版配置、代码与性能 · 6. 别人怎么用 · 7. 欢迎讨论与 PR

---

## 1. 缘起

Maya-HelperPool 是被一台机器的故障“逼”出来的，不是先有架构再找场景：

| 阶段 | 硬件 | 运行 | 发生了什么 |
| :--- | :--- | :--- | :--- |
| **V1.0** | 双路 Xeon E5-2686 v4 · 128 GiB **DDR3-1600** · **单 Tesla P40 24G** | Qwen4-35B-A3B（UD-IQ4_XS，llama.cpp） | 速度不慢，但“智商不够”：连 UTF-8 都能转错，和官方 DeepSeek-V4.1 差距很大。于是决定上真正能打的 DeepSeek。 |
| **V2.0** | EPYC 7532 32C/64T · 256 GiB DDR4-2933 ECC · **双 RTX 3080 20G（魔改涡轮）** | DeepSeek-V4.1-Flash（先跑 1017 的 `UD-Q2_K_XL` / `UD-IQ3_S`，12-16 升级到 **1214 `UD-IQ3_S`**；748B MoE、1M context、Vision、DSpark） | 整机约 ¥20,027。装机验收期间一张 3080 突发故障（焦糊味、掉卡），送修；后来返修卡被退货，只剩一张 3080。 |
| **过渡期** | 保留的一张 **RTX 3080 20G** + 一张闲置的 **老 P40 24G**（当时仍是较小的旧模型 `1017 UD-Q2_K_XL`） | 把 P40 插回机箱，作为 Maya 原生 `DS4_HELPER=1` 的专家缓存卡 | 意外地好用：**在旧模型上** Decode 从约 31–34 提到 35–40 tok/s（`zh_2k` 31.20→36.29、`code_8k` 34.28→38.67），P40 只有约 40°C。P40 算得慢，但“当显存”极其便宜好用。 |
| **3.0 / 本项目** | 3080 20G + **2× Tesla P40 24G（新购的涡轮版）**，总显存 68 GiB | 把上游 `v1.2.19` 的“最多 1 张 helper”改成 **N 张 helper 专家池** → **Maya-HelperPool** | 稳定 35–36 tok/s greedy，显存专家命中 54%–61%。“1 张 Ampere 主卡 + 多张便宜的 P40 24G”成为我们找到的最高性价比路线。 |

> **注意：别把两代模型的速度混在一起。** 上面“过渡期”的 35–40 tok/s 是**旧模型 `1017 UD-Q2_K_XL`** 的成绩（V2.0 §9.8）。后来升级到更大更重的 **`1214 UD-IQ3_S`**（就是本 README §2 的模型）后，单张 P40 只有 **31.6–33.8 tok/s**（N=5：short 31.6 / cold_2k 33.8 / cold_8k 32.3 / suffix 30.9），所以又买了第二张 P40：同一个 1214 IQ3_S 上，第 2 张 P40 再带来 **+9.4% ~ +17.0%**（N=5 同题），显存命中升到 54%–61%，才回到 **35–36 tok/s**。**不是“单 P40 已经 35–40 还要买第二张”。**

**为什么“一主卡 + 多张 P40”是最划算的？** 一张 RTX 3080 20G 扣掉注意力/KV/缓冲后只剩约 425 个专家槽（~7 GB），模型 253.6 GB 的主干专家有约 85% 还得 CPU 从 DDR4 慢慢算。两张二手 P40 24G 每张只要千元级，就能再给出 **49 GiB** 显存，装下 **2,835 个静态专家 + 160 个 recent 动态槽**。实测 **GPU 显存命中 54.4%–61.2%**（纯解码时 CPU lane 只承接 38.8%–45.6% 的专家路由），Decode 从单 3080 的 **23–24.5 tok/s** 提到 **35–36 tok/s**。在 Batch=1 下，花 ¥3,800 再买一张 3080 做两层切分往往有一半时间在等另一半；而便宜的 P40 24G 做专家显存池，正好补上“显存容量便宜”这个缺口。

**项目目标**：让任何有“1 张现代主卡 + 若干张便宜大显存老卡（如 P40 24G）”的人，都能把 Project Maya 变成多辅助卡专家池，并用可复现的测量找到自己的最佳参数。

> 时间线来源：2026-12-11～16 的反重力（Antigravity）会话 `7b25b030-a1e8-4768-9b83-0fdfcee23349`、`7a7d57ce-b00c-4858-ac30-10eec679bc25` 及 `V2.0` / `V3.0` 报告。原话：“这个 qwen 的智商还是太低，和我使用的官方 deepseek v4.1 差距很大，你看他连转个 utf8 都会出错。”

## 2. 实验：0 / 1 / 2 张 P40 的实测性能

模型统一为 `DeepSeek-V4.1-Flash-1214 UD-IQ3_S`（1M FP4 KV，DSpark，Vision，默认无审查 LoRA）；prompt 逐字同题、每用例先跑同长度 warm-up、`temperature=0, top_p=1, seed=42`、`max_tokens=256`、冻结只读 expert-profile、每臂清空临时 KV 槽、`disk_gb=0`、0 Xid / 0 OOM。每格为 **有效 Prefill tok/s / Decode tok/s** 的中位数。

| 配置 | `short_65` | `cold_2k` | `cold_8k` | `200K suffix (~3K new)` |
| :--- | :---: | :---: | :---: | :---: |
| **单 RTX 3080 20G**（无任何辅助卡，N=3） | 19.6 / **23.3** | 262.9 / **22.3** | 750.5 / **24.5** | 298.1 / **24.3** |
| **+ 1× Tesla P40 24G helper**（24.5 GB，PROMPT=0，N=5） | 51.5 / **31.6** | 265.5 / **33.8** | 778.9 / **32.3** | 292.1 / **30.9** |
| **+ 2× Tesla P40 24G helper**（49 GB，D0，28T，PROMPT=0，N=5） | 63.3 / **35.6** | 270.9 / **33.6*** | 684.6 / **35.6** | 302.0 / **34.4** |
| **定版：+2×P40 + `PROMPT[384..4096]` + D0 + CHECK1 + 28T + CUM=.35** | 63.2 / **35.0–35.4** | **322–327** / **34.5–35.0** | ~780 / **35.0–35.7** | **313–330** / **34.7–35.0** |

\* 剔除 2 个 Engram 冷盘离群点后的干净中位数（`n=3`）；全 5 轮中位为 `32.0 tok/s`。

- **单 3080 的 23–24.5 tok/s 是本轮新补测（N=3，2026-12-22 16:29–16:47 JST）**；其余为 `R2`/`T9`/`R4` 历史窗口的 N=5 中位数（同一模型、同题、同协议）。不同窗口有少量状态/Engram 温差，看方向与量级。
- **+1 张 P40 相对单 3080**：Decode 约 **+27% ~ +52%**（suffix 24.3→30.9、2K 22.3→33.8）；**第 2 张 P40 相对单 P40**：Decode **+9.4% ~ +17.0%**（阶段 2 的 N=5 同题四场景）。显存命中提升到单 P40 的约 45%（CPU lane 54.4%）、双 P40 的 54%–61%。
- **8K 冷 Prefill** 三档大致在同一档（约 685–780 tok/s，窗口/状态会漂移；最好窗口 774–780）：它由 3080 那一条 H2D 决定（§3.2），加 P40 不会自动加速超长冷读；**2K / suffix** 的 Prefill 提升来自 `PROMPT` 门控（`384..4096` 新增 token 时让 P40 算自己静态 VRAM 里的专家）：`cold_2k` 270.9→322–327、`suffix` 302→313–330。
- 200K 冷建 ~**169.5 s**（N=1 烟测，T9 窗口）；`suffix` 全部 `reused=199966`（约 3,050 新增 token）。
- 默认生产采样 `temperature=1.0` 下（R5-1-Warm 暖页基线，N=10）：suffix **31.90**、cold_2k **31.95** tok/s。上表全部是 `temp=0` 的 greedy 口径。

## 3. 这套硬件的上限与下限

硬件：`EPYC 7532`（32C/64T，8 通道 DDR4-2933，256 GiB，实测纯只读峰值 **139.71 GB/s** @28T）+ `RTX 3080 20G`（H2D 25.44 GB/s）+ `2× Tesla P40 24G`（各 13.10 GB/s）。三卡并发 H2D 实测 **51.97 GB/s**（51.50–52.36），3080 并发 25.80 没被挤慢。

### 3.1 Decode：已经贴着 DDR4 带宽的平台期

`engine.log` 里一条真实的 200K 纯 Decode 请求（1,457 tokens / 41.394 s = 35.20 tok/s，CPU lane 45.6%）的精确账本：

- 主干路由总次数约 458,160，加 DSpark 草稿专家 20,250 次 → 478,410 picks；CPU-lane 命中 ~218,155 次 → **每产出 1 个 token 约 149.7 次 CPU-lane picks**；
- 同一验证窗口内同专家会合并（5%–10%），每 token 实际从 DDR4 流式读 **约 135–142 个唯一专家 × 16.60 MB = 2.24–2.36 GB/tok**；
- 35.20 tok/s 下，**全周期时间平均 DDR4 专家带宽 = 79–83 GB/s，只占 28T 峰值 139.71 的 57%–60%**（活跃期瞬时已贴墙；余下约 35%–40% 墙钟是 43 层串行调度/尾波、3080 非 MoE 阶段和被拒草稿白读）。

**所以：**

- **理论上限（100% 占满 DDR4 带宽、没有空泡）**：`139.71 / 2.24–2.36 ≈ 59–62 tok/s`，约 **60 tok/s**。
- **当前实测平台**：**35–36 tok/s**（≈ 上限的 57–60%）。R5 把 7 个零代码候选全试了一遍，没有能过主门禁的 → 这就是可复现的“平台期”。
- **下限（无辅助卡）**：单 3080 = **23–24.5 tok/s**；加 1 张 P40 = **31–34**；加 2 张 P40 = **35–36**。

### 3.2 Prefill：8K 冷读贴着 3080 单条 H2D 的墙

- 冷 8K（也是 200K 冷建）时，253.6 GB host 专家权重必须经 **3080 的 25.44 GB/s** H2D 搬一遍：**9.97 s + 固定开销 ~0.52 s = 10.49 s**，对应 eff_prefill 上限约 **8192 / 10.49 ≈ 781 tok/s**。实测最好窗口 774–780 → **约 99%**（另有状态差的窗口落到 ~685–692，见 R4-1 双峰记录；门控 >4096 回退 FLOW，P40 不参与）。
- **2K / suffix** 在 `DS4_HELPER_PROMPT` 门控（`MIN_T=384, MAX_T=4096`）下，让 P40 直接算它自己显存里的 2,835 个专家：`cold_2k` 270.9→322–327（**+19.5%**），`200K suffix` 302→313–330（**+9.2%**），TTFT 从 7.57 s→6.3 s、10.59 s→9.24–9.74 s。不加门控，8K 会从 780 掉到 620–690，200K 冷建会从 169 s 变 240 s——`MAX_T=4096` 是必须的。
- **另一条理论上限（让 P40 也读 host 专家参与 Prefill，R3-5 Path B-lite）**：三路并发 H2D 实测 51.97 GB/s 过线；但 P40（sm_61 无 Tensor Core）用真实 IQ3_S 权重做 GEMM，在 8K 平均每专家 128 行时只有 **3.30 TFLOPS / 5.54 GB/s**（低于 6.0 参考线），40 层单层模型得 **7.99 s / −23.9%**，未到 25% 立项线 → 按预写规则**不立项、未写引擎代码**。若它过线，理论上限可到 ~7.99 s（−23.9%），但那是假设，不是当前实现。
- **保底/最坏**：200K 冷建 ~169.5 s（N=1）；8K TTFT ~10.5 s；200K suffix TTFT ~9.2–9.7 s、Decode ~35。

### 3.3 一表看清上限、实测与下限

| 指标 | 理论上限（理想） | 定版实测 | 单 3080 实测（下限） |
| :--- | :---: | :---: | :---: |
| Greedy Decode | **~60 tok/s**（DDR4 100% 占满） | **35–36 tok/s** | 23–24.5 tok/s |
| 8K 冷 Prefill | **~781 tok/s**（单条 H2D 走完 253.6 GB） | **~780 tok/s**（99% 贴墙） | 750.5 tok/s |
| 2K Prefill（带门控） | — | **~322–327 tok/s** | 262.9 tok/s |
| 200K suffix（带门控） | — | **~313–330 tok/s** | 298.1 tok/s |

> 一句话：**8K Prefill 几乎到墙；Decode 到理论天花板的约 60%，但剩下的 40% 是调度/尾波/非 MoE 串行空泡——R5 试过的 7 个零代码开关都补不上来。想再上一个大台阶，要动内核/调度，或换更大显存/更快主卡，而不是再开一个小开关。**

## 4. 调优史：思路 → 怎么验证 → 结果 → 是否采用

> 纪律：逐字同题；每用例同长度 warm-up；`temperature=0, top_p=1, seed=42`，`max_tokens=256`；`N≥5`（关键裁决 N=10 独立题 ABBA）；报告 95% CI 而不是只报点值。显存/温度/Xid/OOM 全程监控。带 * 的是 N=5 的初筛。

| # | 思路 | 怎么验证的 | 实测结果 | 采用？为什么 |
| :---: | :--- | :--- | :--- | :--- |
| 1 | **N 卡辅助池（第 2 张 P40）** | 阶段 2：N=5 同题、单 P40 vs 双 P40，D0 | Decode **+9.4% ~ +17.0%**；显存专家命中升至 54%–61% | **采用**。约千元买一个 24G 专家池，全套里最大的一次提升 |
| 2 | **DSpark 草稿专家卸载 D1 → D0** | R2-1：同 24.5 GB、N=10 ABBA | Decode 统计持平；D0 释放 **447 个主干专家 ≈7.4 GB**，`helper_ms` ~3.2%→~1.0% | **采用 D0 + `DS4_HELPER_CHECK=1`**；D1 仅作可选 |
| 3 | **自适应 PROMPT 门控 + F16 + OVERLAP**（按新增 token） | R2-2：10 档 new_tokens 精扫 N=5；T9 N=5 | 512..4096 **+4.7%~+32.9%**；6144 −9.14%、8192 −15.67%；T9 `cold_2k` +19.5%、suffix +9.2%、TTFT −16.3%/−8.45%；>4096 回退 | **采用 `MIN_T=384, MAX_T=4096`**。不加门控会在 8K/200K 冷建退化 |
| 4 | **CPU 线程数 / 绑核：28T vs 31T/32T/SMT** | Phase3A 内存带宽曲线；R4-1 N=10 ABBA（显式 32 物理核）；R5-2B N=10（31T） | 只读峰值 28T 139.71、32T 144.70（仅 +3.6%）；R4-1 **32T cold_8k −6.62% CI[−13.84,−0.03]**，仅 short_65 eff +3.40%；31T 三个 Decode 点值为负、suffix `engram_ms` +16.81% 显著 | **采用 28T 显式绑 28 个物理核**（留 4 个核给系统）；32T/31T 不采用 |
| 5 | **`MAYA_DS4_DSPARK_CUM` .50 vs .35** | Phase3A 初筛（首臂 B0 慢态漂移）；R4-2 隔离 ABBA N=10 | suffix Decode **−0.72% CI[−5.02,+2.46]** | **维持 `.35`**；原 +5.57% 未能复现 |
| 6 | **`--dspark-conf` 0.35 vs 默认 0.50**（同开 SAMPLE=1） | R5-1B：N=10，temp=1.0 | suffix **−8.44% CI[−18.31,−3.63]** | **不采用**，维持默认 0.50 |
| 7 | **`DS4_DSPARK_SAMPLE=1`**（真实 temp1.0 采样） | R5-1A N=10；R5-1-Warm N=10（全题预热） | 1A 混合冷页点值 +11.99% CI[−6.12,+29.02]；暖页后 **+0.31% CI[−2.88%,+6.33%]**；接受率 +4.59 pp 显著但 offered −7.67% | **不采用**。“接受率升”不等于端到端更快 |
| 8 | **`MAYA_DS4_DRAFT_COST=1`**（自适应成本窗口） | R5-3：N=10，temp=1.0，`CUM` unset，三频段热身 | suffix **+3.35% CI[−3.35%,+8.69]**；cold2k +3.40% CI[−0.32,+7.72]；接受率显著升 | **不采用**，保留无状态固定 `.35` |
| 9 | **CPU-lane `LANE_WAVE=1` + `LANE_XQ=1`** | R5-2A N=10；`DS4_CPU_FLOW_CHECK=1` 0 differed | suffix **−0.99% CI[−9.73,+7.98]**；cold2k **+4.65% CI[+0.59,+7.10]** 显著 | **不采用**（主指标未过；cold2k 信号留作备忘） |
| 10 | **同比特 Decode 融合开关**（3 组 A/B/C） | Phase3A：N=5，按组捆绑测试 | 无正显著；G_C `short_65` 点值 27.3 vs 36.9（−26%）；`ROUTER_BF16` 实测 0 个 BF16 router | **不采用**（捆绑组，未逐 flag 拆测） |
| 11 | **P40 参与 host 专家 Prefill**（R3-5 Path B-lite） | R4-6：M1 并发 H2D；M2 真实 IQ3_S 专家 GEMM（layer39，384 experts）；M3 单层模型 | M1 51.97 GB/s PASS；M2 r=128 只有 **3.30 TFLOPS / 5.54 GB/s**（<6.0）；M3 **7.99 s / −23.9%**（<25%） | **不立项**（未写引擎代码）；不等于“永远不可行” |
| 12 | **CUDA Graphs** | 可行性评估：需 500–700 MiB free；3080 只余 358 MiB；ROUTER_BF16 省 0 | 未实测 | **暂缓**（要先少放 30–45 个 3080 专家，净收益未知） |
| 13 | **Flow 读前参数**（SPEC_Q / SPEC_WASTE / SETTLE_MS） | R3-6，未测 | — | **暂缓**（低优先） |
| 14 | **slot / prefix / parallel>1 / HELPER_DIRECT / prompt-scratch 共享 / YOCO_KEEP** | 未测或仅代码级评估 | — | **后续版本**（需改代码 / 非单用户场景） |

- **质量验证（R2-4）**：30 题、`temperature=0, seed=42, max_tokens=64`、`top_logprobs=5`。同前缀 Top-5 截断对称 **KL 0.00426–0.00498**、**JS 0.00105–0.00122**（阈值 ≤0.01 / ≤0.002），共前缀 ~951–1,016 位置 → 按**替代分布口径**通过。**原 top-1 ≥99% 门槛未达**（位置 Top-1 仅 67.46% / 64.29%，整题逐字一致 8/30、6/30），不宣称逐字无损；仅覆盖 Top-5 截断。
- 另：`MAYA_DS4_LANE_PARITY=0` 时 CPU lane 与 GPU 的浮点归约顺序不同，**跨冷启 greedy 也不保证逐字一致**（引擎文档已说明，R2-4 与 R5 greedy sanity 都观察到了）。这不是 `SAMPLE=1` 引入的。

## 5. 定版配置、代码与最终性能

### 5.1 定版参数（2026-12-19 部署，2026-12-22 封箱，`helperpool-v1.0.0`）

```sh
# 角色：CUDA0 = RTX 3080 20G (--gpus 0 选主卡)；CUDA1/2 = 2 × Tesla P40 24G
export DS4_HELPER=1,2
export DS4_HELPER_GB=24.5,24.5
export DS4_HELPER_RECENT=4
export DS4_HELPER_CHECK=1          # 启动时逐字节校验 helper 结果
export DS4_FLOW_HELPER=1

# 按本次新增 token (prompt_tokens - reused) 门控的辅助卡 Prefill：
export DS4_HELPER_PROMPT=1
export DS4_HELPER_PROMPT_F16=1      # FP16 激活/输出，PCIe 流量减半
export DS4_HELPER_OVERLAP=1         # 主卡计算与 helper 搬运重叠
export DS4_HELPER_PROMPT_MIN_T=384
export DS4_HELPER_PROMPT_MAX_T=4096

# Decode：28 个物理核显式绑核（跨 16 个 L3/CCX，留 4 个核给系统）
export MAYA_DS4_CPU_LANE_CPUS=0,2,4,6,8,10,12,14,16,18,20,22,24,26,28,30,1,5,9,13,17,21,25,29,3,11,19,27
export MAYA_DS4_DSPARK_CUM=0.35     # DSpark 接受概率累积 cut；.50 无收益
# 不设 DS4_HELPER_DRAFT / DS4_DSPARK_SAMPLE / MAYA_DS4_DRAFT_COST / MAYA_DS4_LANE_WAVE / MAYA_DS4_LANE_XQ
# 不传 --dspark-conf（引擎默认 0.50）——实测 0.35 更慢 8.44%

# 其余定版 env
export MAYA_DS4_ARENA_THP=1
export MAYA_VRAM_LATE_MB=0
export MAYA_DS4_MARKOV_Q8=1
export MAYA_DS4_DRAFT_VRAM=0
export DS4_ENGRAM_CACHE_MB=2048
export DS4_WARM_CAP_GB=236
export MAYA_DS4_SLOT_KEEP=1
export MAYA_DS4_SLOT_KEEP_ABLATE=1
export MAYA_DS4_SLOT_CAP=16
export MAYA_DS4_SLOT_RAM_GB=4
export MAYA_DS4_SLOT_GB=16
export MAYA_DS4_KEEP_THINKING=1
export MAYA_DS4_PREFIX_KEEP=8
export MAYA_DS4_PREFIX_GB=2
```

启动参数（`/etc/maya-deepseek/config.json` 的 args 节选）：`--max-context 1048576 --tp 1 --gpus 0 --threads on --cpu-threads 28 --parallel 1 --vision on --dspark on --reserve-mib 768`，再加 `--pack`（模型 pack）、`--ablate`（可选的无审查 LoRA，本机使用 `--ablate-scale 2.0 --ablate-default on`）。`CUDA_VISIBLE_DEVICES` 用 GPU UUID 锁死 `CUDA0=3080, CUDA1/2=P40`（`CUDA_DEVICE_ORDER=PCI_BUS_ID`）。

### 5.2 代码：这个 Fork 改了什么

`Maya-HelperPool` = 上游 `mw00/project-maya v1.2.19` + 下列改动（MIT，主线见 `main` / `feat/multi-helper-pool`）：

- **`src/ds4/ds4_helper_pool.hpp` / `ds4_model.cu`：N 卡辅助专家池** — `DS4_HELPER=1,2,...` 列表、`DS4_HELPER_GB` 每卡显存上限、全局 expert 热度交错分配（`plan_helper_interleaved`）、每 helper 独立 stream / 线程 / mailbox / `dead` 故障位；单卡故障只让 CPU lane 接管该卡的专家，其它 helper 继续工作。
- **多辅助卡有界显存 Prefill** — `DS4_HELPER_PROMPT=1` 把 prompt 分批（tile ≤2048）送入辅助卡的 `HelperPromptDev` scratch，让 P40 计算它静态池里的专家；`DS4_HELPER_PROMPT_F16=1` 用 FP16 激活/结果，四段 PCIe 流量减半；`DS4_HELPER_OVERLAP=1` 在主卡共享专家计算的同时提前发 helper 请求。
- **按新增 token 的门控** — `DS4_HELPER_PROMPT_MIN_T` / `MAX_T`（`e39feae4`）：`prompt_new_tokens = prompt_tokens - reused`（`fp.ends.back()`），只在 `min ≤ new ≤ max` 时走 helper Prefill；默认 0/0 = 关。本机设 384 / 4096：2K 与 200K suffix 触发；short_65 跳过；8K / 200K 冷建自动回退 FLOW。
- **DSpark 草稿专家卸载** — `DS4_HELPER_DRAFT=1`：把 3 层 ×128 草稿专家（~7.2 GB）放到 helper 显存；本机实测与放 CPU 端到端持平，但占主干槽，所以默认 **D0**（关闭）。
- **槽位/前缀与遥测** — `MAYA_DS4_SLOT_KEEP_ABLATE=1` 等跨会话 KV 复用、`helper_ms` 历史、`reasoning_effort` 遥测（`serve/server.py`）；`Model::tiers()` 修正 helper 主干专家被误算入 SSD 的问题；`DS4_HELPER_CHECK=1` 启动校验每张 helper 的 8 种格式结果逐比特一致。
- 另 cherry-pick 了上游少量修复（如 `#1525` DS4_IQ_AVX2 只读一次、`#1770` 文本中的图片占位符）。完整 diff 见 `git log` 与 `docs/SETTINGS.md` 的 `DS4_HELPER*` 条目。

### 5.3 最终性能（定版，greedy `temp=0, seed=42, max_tokens=256`；多次窗口的中位 / 范围）

| 场景 | 有效 Prefill (tok/s) | TTFT (s) | Decode (tok/s) |
| :--- | :---: | :---: | :---: |
| `short_65` | 63.2–63.3 | ~1.04 | **35.0–35.4** |
| `cold_2k` | **322–327** | 6.26–6.36 | **34.5–35.0** |
| `cold_8k` | **780–782** | 10.48–10.53 | **35.0–35.7** |
| `suffix_3k_after_200k`（~3,050 new） | **313–330** | 9.24–9.74 | **34.7–35.0** |
| `200K 冷建` | — | ~169.5 s（N=1） | — |
| 默认 `temperature=1.0`：suffix / cold_2k | — | — | **31.90 / 31.95**（R5-Warm 基线） |

- GPU 显存专家命中 **54.4%–61.2%**（CPU lane 38.8%–45.6%）；`helper_ms` 只占 `ms_tok` 约 1.3%–1.4%；`engram_ms` ~0.5 ms（冷盘时 2–8 ms，需要预热）。
- 满载：P40 ~40–46°C（~140–146 W），3080 82°C / ~320 W；`0 Xid / 0 OOM`；`disk_gb=0`；200K 冷建 `reused=0`，suffix `reused=199966`。
- **未做 24h soak**（按大王“性能满意后再做”的定调）；这是最终部署后的唯一长期稳定性待办。

## 6. 别人怎么用、怎么找到自己的最佳参数

**适用**：Linux + NVIDIA（我们验证的是 R580 / CUDA 12.4，`-DCMAKE_CUDA_ARCHITECTURES="61;86"`）；主卡 `sm_86`（RTX 30 系）或更新 Ampere，辅助卡 `sm_61` Tesla P40 24G（Pascal 无 Tensor Core，只做 GGUF 专家池与 helper prefill）。其它模型/量化需自行测。

```sh
git clone https://github.com/ifpig/Maya-HelperPool.git
cd Maya-HelperPool
./setup.sh            # 上游的一键 setup：选模型、下载/打包、编译、启动；详细见 docs/SETUP.md
# 或手工编译 maya-ds4（见上游 docs/SETUP.md）：
# cmake -S . -B build-sm61-86 -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CUDA_ARCHITECTURES="61;86"
# cmake --build build-sm61-86 --target maya-ds4 -j16
```

1. 用 GPU UUID 固定顺序：`CUDA_DEVICE_ORDER=PCI_BUS_ID` + `CUDA_VISIBLE_DEVICES=<3080-UUID>,<P40-1-UUID>,<P40-2-UUID>`；`--gpus 0` 选主卡（3080），`DS4_HELPER=1,2` 选中 2 张 P40。
2. 先只开 **`DS4_HELPER=1,2`、`DS4_HELPER_GB=24.5,24.5`、`DS4_HELPER_RECENT=4`、`DS4_FLOW_HELPER=1`、`DS4_HELPER_CHECK=1`**（本机每张 P40 24 GB 关 ECC；`24.5 GB` 是辅助池预留，留足 KV/DSpark/scratch），看日志出现每张 helper 的 CHECK 通过、`helper_dead=0`。
3. 再开 **`DS4_HELPER_PROMPT=1` / `F16=1` / `OVERLAP=1`**；`MIN_T` / `MAX_T` 要用**自己模型的 `new_tokens` 做 10 档精扫**（不要按总上下文）。本机 1214 IQ3_S 的拐点在 (4096, 6144)，实测取 **384 / 4096**；其他模型/量化/CPU 可能不同。
4. `--cpu-threads` = **物理核数 −4**（本机 32−4=28），并用 `MAYA_DS4_CPU_LANE_CPUS` 显式绑到跨 L3/CCX 的物理核 **0,2,…,30,1,5,…,29,3,11,19,27**；先跑纯只读内存带宽曲线验证（本机 28T 139.71、32T 144.70 GB/s，多 4 核只多 3.6%，但 32T 反而因状态波动输 6.6%）。
5. DSpark：保持 `MAYA_DS4_DSPARK_CUM=0.35`，**不传 `--dspark-conf`**（默认 0.50；0.35 显著慢 8.44%）。`DS4_DSPARK_SAMPLE=1`（裸名，严禁 `MAYA_` 前缀）只在 `temperature>0` 生效；本机暖页后 +0.31% 未过门禁，可不设。`MAYA_DS4_DRAFT_COST=1` 未过门禁。`MAYA_DS4_DRAFT_VRAM=0` / `MAYA_DS4_MARKOV_Q8=1` 照抄。
6. **找自己的最佳参数的方法**：先照抄定版基线 → 用你自己的固定题做单变量 ABBA（见下）→ 只把过了“**主指标点值 ≥+1.5%~+2% 且 95% CI>0、副指标不退化**”的开关留下来。不要看单次点值；注意 `engram_ms` 冷盘会让 Decode 少 10%–30%，每块要先预热到 ~0.5 ms，否则会重复我们 `R5-1A` 的“冷页假赢”。

```sh
# 固定基座（本机 1214 IQ3_S 的定版）；DS4_HELPER_PROMPT_MAX_T/MIN_T 按自己硬件扫描
DS4_HELPER=1,2  DS4_HELPER_GB=24.5,24.5  DS4_HELPER_RECENT=4  DS4_FLOW_HELPER=1  DS4_HELPER_CHECK=1 \
DS4_HELPER_PROMPT=1  DS4_HELPER_PROMPT_F16=1  DS4_HELPER_OVERLAP=1  DS4_HELPER_PROMPT_MIN_T=384  DS4_HELPER_PROMPT_MAX_T=4096 \
MAYA_DS4_DSPARK_CUM=0.35  MAYA_DS4_DRAFT_VRAM=0  MAYA_DS4_MARKOV_Q8=1 \
MAYA_DS4_CPU_LANE_CPUS=0,2,4,6,8,10,12,14,16,18,20,22,24,26,28,30,1,5,9,13,17,21,25,29,3,11,19,27 \
maya-ds4 --serve --pack <你的 DeepSeek-V4.1-Flash-1214 UD-IQ3_S pack> --max-context 1048576 --tp 1 --gpus 0 \
  --threads on --cpu-threads 28 --parallel 1 --vision on --dspark on --reserve-mib 768
```

> 不同硬件（主卡带宽/显存、内存通道数、P40 数量）请重新测：这套定版参数只对我们这台 `EPYC 7532 + 256 GiB DDR4-2933 + 3080 20G + 2×P40 24G` 的 `DeepSeek-V4.1-Flash-1214 UD-IQ3_S` 负责。我们只验证了 Linux；上游的 Windows/AMD 支持不代表这里都测过。

## 7. 欢迎讨论与 PR

这只是一个人在 2026 年底折腾出来的社区 Fork，远没到完美。欢迎 Issue / PR 一起研究：

- **更多 P40 辅助卡**（3 张？更多？）— N-helper 池的扩展性、上限、PCIe 拓扑；我们的 2 张只是起点。
- **让 P40 参与 host 专家 Prefill** — M2 的真实 GEMM 已测出瓶颈（3.30 TFLOPS），有没有更快的 IQ3_S/Q3_K kernel 或按 token 归约后只回传的优化？能过 25% 我们就立项。
- **CUDA Graphs / launch 融合 / 尾波调度** — 3080 只剩 358 MiB free；如果腾得出来，或找到不需要额外显存的路径，请试。
- **DSpark / 投机采样新方案** — DFlash2 只有 GLM 路径（DeepSeek 不适用）；若有支持 DeepSeek-V4.1 的 drafter 或新采样策略，欢迎。
- **其它量化/平台** — 换模型、换主卡、换 CPU、换 P40 数量后的数据，只要能复现（同题、N、CI），都欢迎贴。

> **Maya-HelperPool (`helperpool-v1.0.0`)** — *非官方社区 Fork of [Project Maya](https://github.com/mw00/project-maya)（基于 `v1.2.19`）；与 Peasant Smith / Project Maya 无隶属、无背书。* 延续上游 [MIT License](LICENSE)；Qwen4 引擎保留其 Project Maya Attribution License 1.0（见 [LICENSES.md](LICENSES.md)）。
>
> **以下（从 “Project Maya” 大标题起）为上游 Project Maya README 的原文，保留供查阅；本项目特有内容以以上各节为准。**

---

---

<p align="center"><a href="README.md">English</a> | <a href="README.ja.md">日本語</a> | 简体中文 | <a href="README.pt-BR.md">Português</a></p>

<p align="center"><img src="assets/maya-logo.png" width="128" alt="Maya logo"></p>

<h1 align="center">Project Maya</h1>

<p align="center"><b>在你自己的 GPU 上运行 GLM-5.3 (744 B)、GLM-5.3-Flash (321 B)、DeepSeek-V4.1-Flash-1214 和 -1017 (748 B)、MiniMax-M3.1-Flash (428 B)、Hy4-Flash (220 B)、Ling-3.2-air (128 B)、Inkling 2 Small (594 B)、Qwen4-35B-A3B (35 B) 和 Inkling 2 Mini (26 B)</b><br>
私密且快速 · 1 块到最多 16 块 NVIDIA GPU · 支持 AMD、Intel Arc 和 Windows · 聊天、图片、兼容 OpenAI 和 Anthropic 的 API · 同时处理多个请求</p>

<p align="center">
<a href="https://huggingface.co/peasantsmith/GLM-5.3-Flash-Maya-GGUF"><img src="https://raw.githubusercontent.com/mw00/project-maya/badges/glm.svg" alt="GLM-5.3-Flash Maya downloads"></a>
<a href="https://huggingface.co/peasantsmith/GLM-5.3-Maya-GGUF"><img src="https://raw.githubusercontent.com/mw00/project-maya/badges/glm53.svg" alt="GLM-5.3 Maya downloads"></a>
<a href="https://huggingface.co/peasantsmith/DeepSeek-V4.1-Flash-1017-Maya-GGUF"><img src="https://raw.githubusercontent.com/mw00/project-maya/badges/deepseek.svg" alt="DeepSeek-V4.1-Flash Maya downloads"></a>
<a href="https://huggingface.co/peasantsmith/DeepSeek-V4.1-Flash-1214-Maya-GGUF"><img src="https://raw.githubusercontent.com/mw00/project-maya/badges/deepseek1214.svg" alt="DeepSeek-V4.1-Flash-1214 Maya downloads"></a>
<a href="https://huggingface.co/peasantsmith/MiniMax-M3.1-Flash-Maya-GGUF"><img src="https://raw.githubusercontent.com/mw00/project-maya/badges/minimax.svg" alt="MiniMax-M3.1-Flash Maya downloads"></a>
<a href="https://huggingface.co/peasantsmith/Hy4-Flash-Maya-GGUF"><img src="https://raw.githubusercontent.com/mw00/project-maya/badges/hy4.svg" alt="Hy4-Flash Maya downloads"></a>
<a href="https://huggingface.co/peasantsmith/Inkling-2-Mini-Maya-GGUF"><img src="https://raw.githubusercontent.com/mw00/project-maya/badges/inkling.svg" alt="Inkling 2 Mini Maya downloads"></a>
<a href="https://huggingface.co/peasantsmith/Inkling-2-Small-GGUF"><img src="https://raw.githubusercontent.com/mw00/project-maya/badges/inkling-small.svg" alt="Inkling 2 Small downloads"></a>
<a href="https://huggingface.co/peasantsmith/Ling-3.2-air-Maya-GGUF"><img src="https://raw.githubusercontent.com/mw00/project-maya/badges/ling.svg" alt="Ling-3.2-air Maya downloads"></a>
<a href="https://huggingface.co/peasantsmith/Qwen4-35B-A3B-FITQ"><img src="https://raw.githubusercontent.com/mw00/project-maya/badges/qwen4.svg" alt="Qwen4-35B-A3B Maya downloads"></a>
<a href="https://huggingface.co/peasantsmith/CYBER-FROST-3.8-PS-GUFF"><img src="https://raw.githubusercontent.com/mw00/project-maya/badges/qwen38.svg" alt="Qwen3.8-Flash-Next downloads"></a>
</p>

<p align="center">由 <b>Peasant Smith</b> (<a href="https://github.com/mw00">@mw00</a>) 创建并主导，与 <b><a href="https://github.com/needmorevram">@needmorevram</a></b> 共同维护</p>

<p align="center"><a href="https://github.com/sponsors/mw00"><img src="https://img.shields.io/badge/Sponsor_on_GitHub-ea4aaa?logo=githubsponsors&logoColor=white&style=for-the-badge" alt="Sponsor on GitHub" height="40"></a>
<a href="https://buymeacoffee.com/peasantsmith"><img src="https://img.shields.io/badge/Buy_me_a_coffee-FFDD00?logo=buymeacoffee&logoColor=black&style=for-the-badge" alt="Buy Me A Coffee" height="32"></a><br>
<sub>Project Maya 是免费的。如果它在你的电脑上运行良好，欢迎赞助，用于购买测试硬件和支持开发。</sub></p>

这么大的模型通常需要数据中心。Maya 让你用手头现有的硬件运行其中七个：
**GLM-5.3**、**GLM-5.3-Flash**、**DeepSeek-V4.1-Flash-1214** 和 **-1017**、**MiniMax-M3.1-Flash**、**Hy4-Flash**、**Ling-3.2-air** 和 **Inkling 2 Small**，以及更小的 **Qwen4-35B-A3B** 和 **Inkling 2 Mini**。每个模型都有专门为它打造的引擎。引擎把你的对话最常用的专家 (experts) 放在 GPU 上，接下来会用到的放在内存里，其余的放在 NVMe 固态硬盘上，并随着聊天不断调整。它会测量你的 GPU、CPU、内存和固态硬盘并自动调优。数据不会离开你的机器。

- **快：** 两块 RTX 5090 加一块 RTX 4090 最高 149 tokens/s，两块 H100 为 124，四块 RTX 4090 为 118，一块 RTX PRO 6000 为 81，单块 RTX 5090 也能达到 30 以上。[真实用户的实测数据](#how-fast-is-it)。
- **接近原版：** Maya 自己的 GLM-5.3-Flash 量化版本保留了 FP8 模型零样本准确率的 97.7-99.2%；DeepSeek V4.1 (1017) · Maya-S 与原版选择相同下一个 token 的概率为 92.6%，MiniMax M3.1 · Maya-S 为 87.6% (各类别平均值)。
- **接入你的工具：** 兼容 OpenAI 和 Anthropic 的 API，支持工具调用，可直接用于编程智能体。
- **同时处理多个请求：** GLM-5.3-Flash、DeepSeek-V4.1-Flash (1214 和 1017) 和 MiniMax-M3.1-Flash 最多可同时回答 8 个请求，适合运行多个会话的智能体，或多人共用一台电脑。
- **开箱即用：** 浏览器里的聊天和实时监控、能读图的模型都支持图片、思考级别、可下载 / 加载 / 删除模型的 Models 页面、Turbo 按钮，以及一条命令完成的安装。

Qwen4 引擎（`src/qwen4moe/`）采用自己的许可证 Project Maya Attribution License 1.0：
*Qwen4 engine by Peasant Smith / Project Maya - https://github.com/mw00/project-maya* —— 适用路径见
[LICENSES.md](LICENSES.md)。

## <a name="quick-start"></a>快速开始

```sh
git clone https://github.com/mw00/project-maya.git && cd project-maya
./setup.sh
```

安装程序会询问你想用哪个模型，下载它，一次性构建所有内容，并**启动模型**。然后打开 `http://127.0.0.1:8080`。Windows 请用 `START-MAYA.bat` 代替 `./setup.sh`。详见[安装](#install)。

全部文档：[docs/README.md](docs/README.md)

## <a name="the-models"></a><a name="deepseek-v41-flash-1017-new"></a><a name="minimax-m31-flash-new"></a>选择你的模型

每个 Maya 量化版本都以模型名加档位命名：XS、S、M 或 L，按专家保留的位数划分。安装程序会为你的电脑推荐一个；想自己选，请给出它的安装 ID：`./setup.sh --model glm-maya-s24`。

| 模型 | Maya 量化 · 安装 ID | 大小 | 适用场景 |
| --- | --- | ---: | --- |
| **[GLM-5.3-Flash](https://huggingface.co/zai-org/GLM-5.3-Flash)**<br><sub>zai-org · MIT · 321 B，激活 18 B · 最高 1M 上下文</sub> | **Maya-S** (默认) · `glm-maya-s` | 96.5 GB | 内存池 (内存与显存之和) 较小的电脑 |
| | Maya-S24 · `glm-maya-s24` | 94.7 GB | 24 GB 及以下的显卡：显卡多出约 1.5 GB 用于专家，解码 +14% |
| | Maya-XS · `glm-maya-xs` | 73.4 GB | 64 GB 内存加 24 GB 显卡的电脑，128K 上下文 |
| | Maya-M · `glm-maya-m` | 116 GB | 更大的内存池；面向工具调用和前端代码 |
| | Maya-M-Derisked · `glm-maya-m-derisked` | 116 GB | 经 [Blackfrost_AI](https://x.com/Blackfrost_AI) 修改权重、减少一刀切拒绝的 Maya-M；实验性 |
| | Maya-L · `glm-maya-l` | 156.3 GB | 最大的内存池；最接近原版 |
| **[GLM-5.3](https://huggingface.co/zai-org/GLM-5.3)**<br><sub>zai-org · [自有许可证](https://huggingface.co/zai-org/GLM-5.3) · 744 B，激活 40 B · 最高 1M 上下文 · 仅文本</sub> | **Maya-XS** · `glm-5.3-maya-xs` | 170.0 GB | 192 GB 内存池 (VRAM 与 RAM 合计) 即可容纳整个模型；NVIDIA (V100 及更新) 和 AMD ([详情](docs/GLM53.md)) |
| | UD-IQ2_M (unsloth) · `GLM-5.3-UD-IQ2_M` | 238.6 GB | 最大的内存池；更接近原始模型 |
| **[DeepSeek-V4.1-Flash-1214](https://huggingface.co/deepseek-ai/DeepSeek-V4.1-Flash-1214)**<br><sub>DeepSeek · MIT · 748 B · 最高 1M 上下文 · 可读图片</sub> | **[Maya-XS](https://huggingface.co/peasantsmith/DeepSeek-V4.1-Flash-1214-Maya-GGUF)** (推荐) · `deepseek-1214-maya-xs` | 283 GB | 模型、草稿模型和视觉塔约占 121 GB 内存 (n-gram 表留在固态硬盘上)；也可在 Intel Arc 上运行 (实验性) |
| | unsloth 的 9 个 GGUF，UD-IQ1_S 到 UD-Q8_K_XL · `deepseek-1214-ud-iq1_s` ... | 含表 284-467 GB | 每个都附带 Maya 的 n-gram 表、草稿模型和视觉塔 |
| **[DeepSeek-V4.1-Flash-1017](https://huggingface.co/deepseek-ai/DeepSeek-V4.1-Flash-1017)**<br><sub>DeepSeek · MIT · 748 B</sub> | **Maya-S** (默认) · `deepseek-maya-s` | 340 GB | 任意内存大小：显存和内存放不下的部分从固态硬盘读取 |
| | Maya-XS (v2) · `deepseek-maya-xs` | 277 GB | 整个模型装进 128 GB 电脑的内存 (Engram 表留在固态硬盘上)；v2 比 v1 更接近原版约 12%，写作速度快约 20% - 再次运行安装程序会提示更新 |
| **[MiniMax-M3.1-Flash](https://huggingface.co/MiniMaxAI/MiniMax-M3.1-Flash)**<br><sub>MiniMax · [MiniMax Community License](LICENSE.minimax-m31) · 428 B，激活 23 B · 最高 1M 上下文</sub> | Maya-XS · `minimax-maya-xs` | 93 GB | 整个模型装进 128 GB 电脑的内存 |
| | Maya-S · `minimax-maya-s` | 122 GB | 更接近原版 |
| **[Hy4-Flash](https://huggingface.co/tencent/Hy4-flash)**<br><sub>腾讯 · [Tencent Hy License](LICENSE.hy4-flash) · 220 B · 最长 1M 上下文 · 支持图片 · NVIDIA、AMD (Linux)</sub> | Maya-XS · `hy4-flash-maya-xs`<br>Maya-S · `hy4-flash-maya-s`<br>Maya-M · `hy4-flash-maya-m`<br>Maya-L · `hy4-flash-maya-l` | 44.8 GB<br>53.0 GB<br>68.4 GB<br>89.5 GB<br>各加一个共用的 63.4 GB n-gram 表 | 内存与显存合计约 56-64 GB (Maya-XS，8 GB 及以上的显卡)、68-80 GB (Maya-S)、80-96 GB (Maya-M) 或 104-128 GB (Maya-L) 的电脑；Maya-S、Maya-M 和 Maya-L 需要 12 GB 及以上的显卡；n-gram 表留在固态硬盘上 |
| **[Inkling 2 Mini](https://huggingface.co/thinkingmachines/Inkling-2-Mini)**<br><sub>Thinking Machines · Apache 2.0 · 26 B · 最高 1M 上下文 · 可读图片 · NVIDIA、Linux 上的 AMD</sub> | [Maya-L](https://huggingface.co/peasantsmith/Inkling-2-Mini-Maya-GGUF) GGUF · `inkling-2-mini` | 17.6 GB | 8 GB 及以上的显卡：放不下的专家留在内存中；24 GB 及以上时整个模型都在显存中 |
| **[Inkling 2 Small](https://huggingface.co/thinkingmachines/Inkling-2-Small)**<br><sub>Thinking Machines · Apache 2.0 · 594 B，激活 ~17 B · 最高 1M 上下文 · 可读图片 · NVIDIA、Linux 上的 AMD</sub> | [IQ2_XXS-mix](https://huggingface.co/peasantsmith/Inkling-2-Small-GGUF) GGUF · `inkling-2-small` | 150 GB | RAM + VRAM 合计约 150 GB 的 PC：一张或多张 12 GB 起的显卡（Linux 上最多 8 张）（放不进显存的专家留在内存中），或 192 GB 的 Ryzen AI Max；模型自带的 MTP 草稿模型 |
| | [IQ1_S-mix](https://huggingface.co/peasantsmith/Inkling-2-Small-GGUF) GGUF · `inkling-2-small-iq1_s-mix` | 129.7 GB | RAM + VRAM 合计约 130 GB 的 PC（150 GB 的文件放不下时，安装程序选择它）；相同的草稿模型，可读图片 |
| **[Ling-3.2-air](https://huggingface.co/inclusionAI/Ling-3.2-air)**<br><sub>inclusionAI · MIT · 128 B · 每层 512 个专家，每个 token 用 8 个 · 最高 262,144 上下文 · 可读图片 · NVIDIA (Linux 和 Windows)、Linux 上的 AMD</sub> | [Maya-S](https://huggingface.co/peasantsmith/Ling-3.2-air-Maya-GGUF) · `ling-3.2-air-maya-s`<br>Maya-M · `ling-3.2-air-maya-m`<br>Maya-L · `ling-3.2-air-maya-l` | 36.9 GB<br>46.0 GB<br>59.2 GB | 显存 + 内存放得下文件的电脑 (安装程序选能放下的最大一档；显存放不下的部分在 CPU 上计算)；思考开/关、工具调用、用模型自带 MTP 块的草稿 |

**哪个模型适合你的电脑？** 请看 [docs/MEMORY.md](docs/MEMORY.md)，里面有每个模型的推荐内存（VRAM 与 RAM 合计）。

它们都能在 V100 / RTX 20 及更新的 NVIDIA 显卡上运行，也支持 AMD 和 Windows (见[你需要什么](#what-you-need))；Hy4-Flash 支持 NVIDIA (Linux 和 Windows) 以及 Linux 上的 AMD (Strix Halo / Gorgon Halo、Radeon 显卡)，在能运行它的每块显卡上都能读取图片 (包括 8 GB 显卡)。DeepSeek 的大小包含其 Engram 表。安装程序还提供 unsloth 的 9 个 DeepSeek-V4.1-Flash-1214 GGUF (每个都附带 Maya 的 n-gram 表、草稿模型和视觉塔)、1017 的 unsloth GGUF、turboderp 和 LibertAIDAI 的 DeepSeek EXL3 量化、orcarouter 的 abliterated DeepSeek、Mia-AiLab 的 MiniMax EXL3 量化、turboderp 的 GLM EXL3 量化，以 Q5_K_M GGUF 提供的 Qwen-3.8-Flash-Next (CYBER-FROST)，以及以 unsloth 的 UD-IQ2_XS GGUF 提供的 Qwen-3.8-Flash-Next 本身 (两者都支持图片) ([其设置](docs/SETTINGS.md#qwen-38-flash-next-cyber-frost))。Ling-3.2-air 支持 Linux 和 Windows 上的 NVIDIA (V100 / RTX 20 及更新) (`./maya.sh --setup --model ling-3.2-air-maya-s`；[docs/LING.md](docs/LING.md))。**每个模型的文件、草稿模型、图片和选项：[docs/MODELS.md](docs/MODELS.md)。**

## <a name="quality"></a>质量

Maya 的量化版本由各模型公开发布的权重制作，并与原版对比测量：

- **GLM-5.3-Flash · Maya 量化**保留了 FP8 模型零样本准确率的 97.7-99.2%，下一个 token 与原版一致的比例为 83-90% (Maya-L：99.2%，90%)。制作与测量方法：[MAYA-S](bench/results/MAYA-S.md)、[MAYA-S24](bench/results/MAYA-S24.md)、[MAYA-M](bench/results/MAYA-M.md)、[MAYA-L](bench/results/MAYA-L.md)。
- **DeepSeek V4.1 (1017) · Maya-S** 与原版选择相同下一个 token 的概率为 92.6%。
- **MiniMax M3.1 · Maya-S** 为 87.6% (各类别平均值)。
- **Hy4-Flash · Maya 量化** 为 88.5% (Maya-XS) 到 96.6% (Maya-L)，KL 散度从 0.16 降到 0.012；与腾讯自己的 GGUF 的对比图见[模型卡](https://huggingface.co/peasantsmith/Hy4-Flash-Maya-GGUF)。
- **Ling-3.2-air · Maya 量化** 为 88.1% (Maya-S)、91.1% (Maya-M) 和 93.8% (Maya-L)。

更多内容见各模型在 [Hugging Face](https://huggingface.co/peasantsmith) 上的模型卡。

## <a name="how-fast-is-it"></a>有多快？

以下是用户在真实机器上的测量结果，大多使用 `./maya.sh --bench` (解码：三次贪心解码的 256 token 回答；预填充：8K token 的提示，除非该行另有说明)。想分享你的结果：先运行 `--bench`，再运行 `--report`，然后发到 [GitHub issue](https://github.com/mw00/project-maya/issues)。

每一行都注明了测得结果所用的 Maya 版本。

<details><summary><b>GLM-5.3-Flash 速度基准</b></summary>

| 机器 | 模型 | 解码 (写出回答) | 预填充 (读取提示) | 版本 | 提交者 |
| --- | --- | ---: | ---: | --- | --- |
| **2x RTX 5090 32 GB + RTX 4090 48 GB** (PCIe 5.0 x8, 5.0 x8, 4.0 x4), Core i7-13700K, 188 GB RAM | Maya-S / Maya-M-Derisked (DFlash2), 32K context | **148.6 / 123.4 tokens/s** | 2605 / 2341 tokens/s | v1.1.26 | @prismaillya17 (#498) |
| **2x H100 80 GB** (PCIe 5.0), Xeon Platinum 8488C, 504 GB RAM | Maya-L / Maya-M-Derisked, 1M context | **122.4 / 123.7 tokens/s** | 2099 / 1986 tokens/s | v1.1.11 | @Molyleaf (#258, #259) |
| **4x RTX 4090 24 GB** (PCIe 4.0 x16), Xeon w7-3445, 62 GB RAM | Maya-S24 | **118 tokens/s** | 4129 tokens/s | v1.0.31 | @0xPreDa (#89) |
| **8x RTX 3090 24 GB** (PCIe 4.0, six x16 and two x8), EPYC 7402P, 126 GB RAM | EXL3-4.05bpw (DFlash2), 1M context | **117.4 tokens/s** | 1470 tokens/s | v1.1.15 | @MarkMakers (#414) |
| **4x RTX 3090 24 GB** | Maya-S24 / Maya-M (DFlash2), 256K context | **100.8 / 86.5 tokens/s** | 979 / 907 tokens/s | v1.1.19 | @Whamp (#349) |
| **2x A100 80 GB** (PCIe 4.0 x16), EPYC 7742 (a VM, 25 threads), 161 GB RAM | Maya-M, 128K context | **91.9 tokens/s** | - | v1.1.19 | @driona-will-fluff (#326) |
| **RTX PRO 6000 Blackwell 96 GB**, Ryzen 7 9800X3D, 61 GB RAM | Maya-M, 256K context | **81.0 tokens/s** | 3102 tokens/s | v1.1.7 | @yundddd (#172) |
| **4x Tesla V100 32 GB** (PCIe 3.0 x16), 2x Xeon E5-2630 v4, 126-504 GB RAM, SATA SSD | Maya-S / Maya-M / Maya-L, 32K context | **69.7 / 67.2 / 43.3 tokens/s** | 730 / 713 / 627 tokens/s | v1.1.36 | @HansStrupat (#327, #340, #653) |
| **6x Tesla V100-SXM2 16 GB** (IBM AC922: 2x POWER9, 183 GB RAM, PCIe 3.0 x2 each), RHEL 8 | Maya-S24, 1M context | 69.6 tokens/s | 692 tokens/s (464 at 2K) | v1.1.46 + #753 | @jefflaichunyin (#754) |
| **4x Tesla V100-SXM2 32 GB** (NVLink 2.0) | Maya-S, 32K context | 68.4 tokens/s | 549 tokens/s | v1.1.18 | @jeremiahlangner (#333) |
| **4x Tesla V100-SXM2 16 GB**, Xeon E5-2643 v4, 63 GB RAM | Maya-XS, 128K context | 64.0 tokens/s (after `--calibrate`) | 596 tokens/s | v1.1.63 | @atollerus-tm (#997) |
| **1x H100 80 GB** (PCIe 5.0 x16), Xeon Platinum 8488C, 504 GB RAM | Maya-M-Derisked, 1M context | 61.4 tokens/s | 2014 tokens/s | v1.1.15 | @Molyleaf (#260) |
| **2x NVIDIA CMP 170HX 64 GB** (PCIe Gen2 x4 each), 2x Xeon E5-2690 v4, 91 GB RAM | Maya-M, every expert in VRAM | 61.3 tokens/s | 514 tokens/s | v1.0.6 | @ZackO2o (#22) |
| **2x RTX A6000 48 GB** (PCIe 4.0 x8), Core i9-13900K, 128 GB RAM, SATA SSD | Maya-S / Maya-M / Maya-L, 131K-token prompts | 60.7 / 50.9 / 32.1 tokens/s | 1726 / 1629 / 1298 tokens/s (131K) | v1.1.20 | @everson (#371) |
| **4x RTX 4090 24 GB** (PCIe 4.0 x16), Xeon Platinum 8380, 251 GB RAM, SATA SSD | Maya-L, 1M context | **60.6 tokens/s** | 1458 tokens/s (654 at 2K) | v1.1.57 | @oscarlius (#938) |
| **4x AMD Instinct MI100 32 GB** (gfx908, PCIe 4.0 x16 each), EPYC 7402, 252 GB RAM | Maya-S24, 256K context | 58.5 tokens/s | 493 tokens/s (455 at 2K) | v1.1.12 | @nsaxploit (#229) |
| **2x RX 7900 XTX 24 GB** (PCIe 4.0 x4 each) + **Radeon 8060S** helper (Ryzen AI Max+ 395, 128 GB) | Maya-M, up to 512K context | 56.0 tokens/s (50.1 after a 456K-token prompt) | 907 tokens/s (114K) | v1.1.25 + #454-#457 | @pepuscz (#458) |
| **2x RTX 5880 Ada 45 GB** (PCIe 4.0 x16), Xeon Gold 5420+, 393 GB RAM | Maya-L, 256K context | 54.5 tokens/s | 1401 tokens/s | v1.1.4 | @vjsyong (#149) |
| **2x NVIDIA CMP 170HX 40 GB** (PCIe Gen2 x16 each), Xeon w3-2423, 128 GB DDR5 | Maya-S, 128K context | 54.3 tokens/s | 831 tokens/s | v1.1.15 | @nvsofts (#263) |
| **2x RTX 3090 24 GB** (PCIe 4.0 x16, NVLink, power-capped at 252 W), Threadripper PRO 3975WX, 512 GB RAM | Maya-M / Maya-L, 128K context | 54.1 / 40.3 tokens/s | 936 / 850 tokens/s | v1.1.23 | @ksim63-gif (#404) |
| **2x RTX 3090 24 GB** (PCIe 4.0 x16, power-capped at 225 W), Threadripper 3970X, 128 GB RAM | Maya-S24 | 53.0 tokens/s | 885 tokens/s | v1.1.2 | @briepala (#135) |
| **3x Tesla V100 32 GB** (PCIe 3.0 x16), 2x Xeon E5-2696 v3, 128 GB DDR3L, Windows 10 | Maya-S, 128K context | 52.9 tokens/s | 616 tokens/s | v1.1.20 | @noahark (#346) |
| **RTX PRO 6000 Blackwell 96 GB** (PCIe 5.0 x16), Ryzen 9 9950X3D, 253 GB RAM, Windows 11 | Maya-L, 512K context | 48.8 tokens/s | 3810 tokens/s | v1.1.43 | @Andrey0710 (#730) |
| **4x Tesla V100 32 GB** (PCIe 3.0 x16), 24 CPU cores, a 100 GiB RAM limit | Maya-L, 32K context | 48.3 tokens/s (after `--calibrate`) | 499 tokens/s | v1.1.3 | @areslp ([#130](https://github.com/mw00/project-maya/issues/130)) |
| **2x Radeon AI PRO R9700 32 GB** (gfx1201), Core i5-13500, 96 GB DDR5 | Maya-S, 128K context | 45.2 tokens/s | 848 tokens/s | v1.1.57 | @rim-jaynor (#942) |
| **2x Radeon AI PRO R9700 32 GB** (gfx1201, PCIe 4.0 x16 each, 240 W), EPYC 7313, 256 GB RAM | Maya-M-Derisked, 256K context | 44.4 tokens/s | 703 tokens/s | v1.1.28 | @knoodrake (#509) |
| **4x RTX 3090 24 GB** (PCIe 4.0 x8 behind one switch), Xeon Platinum 8260M, 376 GB RAM | Maya-L, 1M context | 44.2 tokens/s (tuned) | 698 tokens/s | v1.1.17 | @foureight84 (#302) |
| **2x Radeon AI PRO R9700 32 GB** (gfx1201, PCIe 4.0 x8 each), Ryzen 5 3600, 64 GB RAM | Maya-S24 / Maya-M-Derisked, 256K context | 44.1 / 24.9 tokens/s | 704 / 617 tokens/s | v1.1.20 | @gegnep (#395) |
| **2x RTX 3090 24 GB** (PCIe 4.0 x16, power-capped at 250 W), EPYC 7452, 256 GB RAM | Maya-M / Maya-L, 128K context | 44.0 / 30.2 tokens/s | 860 / 801 tokens/s | v1.1.4 | @orochifj (#165) |
| **8x AMD Instinct MI50 32 GB** (gfx906, PCIe), EPYC 7K62, 112 GB RAM | Maya-L, 128K context | 43.3 tokens/s | 288 tokens/s | v1.1.52 | @abluesheep (#830) |
| **2x RTX 3090 24 GB** (PCIe 4.0 x8 each), Ryzen 7 5800X3D, 126 GB RAM, NVMe | Maya-S24, 256K context | 42.9 tokens/s | 879 tokens/s (411 at 2K) | v1.1.25 | @drrck82 (#169) |
| **RTX PRO 6000 Blackwell 96 GB** (PCIe 5.0 x16), Ryzen 9 9950X3D, 253 GB RAM, Windows 11 | Maya-L, a coding-agent session grown from 265K to 482K tokens | 42.4 tokens/s (median of 51 answers) | - | v1.1.53 | @Andrey0710 (#873) |
| **2x RTX 4090 24 GB** (PCIe 3.0 + 4.0 x16), 2x Xeon Silver 4309Y, 188 GB RAM | Maya-S24 | 40.5 tokens/s | 1271 tokens/s | v1.1.0 | @fuad00 (#122) |
| **RTX PRO 6000 Blackwell 96 GB** (PCIe 4.0 x16), Ryzen 5 5600, 92 GB DDR4 | Maya-L, 1M context | 39.6 tokens/s | 2708 tokens/s (3246 warm) | v1.1.28 | @QueTensors (#532) |
| **4x Tesla T10 15 GB** (PCIe 3.0 x16), Xeon E5-2680 v4, 63 GB RAM | Maya-S24, 100K context | 38.4 tokens/s | 393 tokens/s | v1.1.16 | @zeallag (#291) |
| **RTX 5090 32 GB** (PCIe 5.0 x16), Ryzen 9 9950X3D, 96 GB DDR5, Windows 11 | Maya-XS, 64K context, tuned | 36.8 tokens/s | 2884 tokens/s (1608 at 2K) | v1.1.74 | @ahostbr (#1177) |
| **2x Tesla V100 32 GB** (PCIe 3.0 x16 each, power-capped at 150 W), EPYC 7V12, 256 GB DDR4-3200 | Maya-L, 128K context | 34.9 tokens/s (after `--calibrate`) | 589 tokens/s | v1.1.52 | @scranst (#939) |
| **2x Tesla V100 32 GB** (PCIe 3.0 x8 each), Ryzen 9 7945HX3D, 96 GB RAM | Maya-M / Maya-L | 33.8 / 13.3 tokens/s | 490 / 372 tokens/s | v1.1.11 | @nkhaooat (#208) |
| **RTX 3090 24 GB + RTX 3060 12 GB** (PCIe 4.0 x16), EPYC 7702P (8-channel DDR4), 141 GB RAM (a VM) | Maya-M, 128K context | 33.7 tokens/s | 682 tokens/s | v1.1.4 | @erikash (#157) |
| **2x RX 9070 16 GB** (gfx1201, PCIe x8 each), Ryzen 9 9950X, 89 GB RAM | Maya-S24, 128K context, tuned | 33.0 tokens/s | 562 tokens/s | v1.1.56 | @bob-u (#934) |
| **AMD Radeon 8065S** (Ryzen AI Max+ PRO 495, 192 GB, 160 GB of it for the GPU), Windows 11 | Maya-S, 32K context | 31.5 tokens/s | 342 tokens/s | v1.1.37 | @tobitege (#663) |
| **RTX 5090 32 GB**, Ryzen 9 7950X, 96 GB DDR5 | Maya-M | 30+ tokens/s | ~2000 tokens/s | before v1.0.30 | @siganos (#43) |
| **2x RTX 3090 24 GB** (PCIe 4.0 x16, NVLink), Threadripper PRO 3955WX, 247 GB RAM | EXL3-3.05bpw, 128K context | 29.2 tokens/s | - | v1.1.9 | @catonooka (#187) |
| **2x Tesla P40 24 GB** (Pascal, PCIe 3.0 x16), EPYC 7302P (a VM), 184 GB RAM | Maya-S24 / Maya-L | 28.0 / 16.9 tokens/s | 202 / 194 tokens/s | v1.1.11 + #214 | @Jw88888 (#212) |
| **RX 7900 XTX 24 GB + Radeon 8060S** helper (Ryzen AI Max+ 395, 128 GB) | Maya-S24, 114K-token prompts | 27.5 tokens/s | 836 tokens/s (114K) | v1.1.17 | @pepuscz (#311) |
| **1x RTX 3090 24 GB** (PCIe 4.0 x16), EPYC 7702P (8-channel DDR4), 141 GB RAM (a VM) | Maya-M, 128K context | 27.0 tokens/s | 1069 tokens/s | v1.1.4 | @erikash (#157) |
| **RTX 4080 SUPER 32 GB** (a 32 GB modded card), Threadripper 3970X, 157 GB RAM, SATA SSD | Maya-S24, 262K context | 26.7 tokens/s | 1552 tokens/s | v1.1.11 | @Micro-ATP (#200) |
| **3x Tesla V100 16 GB** (PCIe 3.0 x16), 2x Xeon E5-2690 v4, 62 GB RAM | Maya-S, 128K context | 26.6 tokens/s | 497 tokens/s | v1.1.11 | @saatvik-viniak (#211) |
| **4x RTX 3080 20 GB**, 64 GB DDR4 | Maya-M, 512K context | 26.3 tokens/s (a day of use) | - | v1.0.33 | @CoolJohn-lab (#104) |
| **1x RTX 3090 24 GB** (power-capped at 225 W), Threadripper 3970X, 128 GB RAM | Maya-S24 | 26.0 tokens/s | 913 tokens/s | v1.1.2 | @briepala (#135) |
| **1x L40S 48 GB** (vGPU), Xeon Platinum 8580 (a VM, 32 vCPUs), 504 GB RAM | UD-Q4_K_XL / UD-Q5_K_XL / Q8_0, 512K context | 26.0 / 22.3 / 17.8 tokens/s | 1987 / 1877 / 1750 tokens/s (185K) | v1.1.32 | @talisp (#577) |
| **RTX 4090 24 GB** (PCIe 4.0 x16), 2x Xeon Silver 4310, 251 GB RAM | Maya-S24, 32K context | 25.7 tokens/s | 1963 tokens/s | v1.1.24 | @oscarlius (#420) |
| **RTX PRO 4000 Blackwell 24 GB**, Core i9-13900K, 128 GB DDR5 | Maya-S24 | 24.7 tokens/s | 1146 tokens/s | v1.1.7 | @morrisfamily (#174) |
| **2x Tesla V100 16 GB** (PCIe 3.0 x16), 2x Xeon E5-2696 v4, 128 GB DDR3-1866 | Maya-M, 256K context | 24.6 tokens/s (normal sampling) | 1092 tokens/s (12K) | v1.1.49 | @c200762620-max (#790) |
| **RTX 5090 32 GB** (PCIe 5.0 x16), Core i9-13900K, 64 GB RAM, Windows 11 | Maya-S, 128K context | 23.0 tokens/s | 2173 tokens/s | v1.1.3 | @gianbing (#139) |
| **4x Tesla T4 16 GB**, Xeon E5-2660 v2, 220 GB RAM | Maya-S | 22.6 tokens/s | 416 tokens/s | v1.0.16 | @ksanislo (#36) |
| **2x RTX 2080 Ti 22 GB** (modded, NVLink, PCIe 3.0 x16, 250 W), Xeon E5-2686 v4, 247 GB RAM, SATA SSD | Maya-M, 1M context | 22.0 tokens/s | 533 tokens/s | v1.1.36 | @blackxwhite88 (#675) |
| **Radeon AI PRO R9700 32 GB** (gfx1201), Core i5-14400F, 128 GB RAM | Maya-S | 21.4 tokens/s | - | v1.1.12 | @potatopote-debug (#213) |
| **1x NVIDIA CMP 170HX 64 GB** (PCIe Gen2 x16), Core i7-9700K, 32 GB RAM | Maya-S24, 32K context | 20.6 tokens/s | 797 tokens/s | v1.1.8 | @Kanorin-chan (#281) |
| **2x Quadro RTX 5000 16 GB** (Turing, PCIe 3.0 x16 each, 200 W), Xeon W-2133, 94 GB RAM | Maya-S, 128K context | 18.8 tokens/s | 494 tokens/s | v1.1.39 | @arpleasa (#707) |
| **AMD Radeon 8060S** (Ryzen AI Max+ 395, 128 GB, 96 GB of it for the GPU), Windows 11 | Maya-S | 18.3 tokens/s | 320 tokens/s | v1.0.30 | @LIN-LAB-AI (#102) |
| **RTX 3090 Ti 24 GB** (PCIe 3.0 x16, a VM), EPYC 7302P, 240 GB RAM | Maya-L, 32K context | 18.2 tokens/s (tuned, #177) | 791 tokens/s | v1.1.7 | @Jw88888 (#177) |
| **3x Tesla P100 16 GB** (Pascal; PCIe 3.0 x8, 3.0 x8, 2.0 x4), Ryzen 5 2600, 64 GB RAM | Maya-S24, 64K context | 17.9 tokens/s | 105 tokens/s | v1.1.28 + #479 | @maxlawrie (#504) |
| **2x RX 6800 16 GB** (gfx1030, PCIe 3.0 x16 each), Core i9-7980XE, 256 GB DDR4-2666 | Maya-L, 1M context | 16.7 tokens/s | 195 tokens/s | v1.1.56 | @digitalhomesteader (#895) |
| **RTX 4090 24 GB**, Ryzen 7 9700X, 64 GB RAM | Maya-S24, 32K context | 16.6 tokens/s | 1320 tokens/s | before v1.1.17 | @MagikEh (#274) |
| **RTX 5070 12 GB** (PCIe 4.0 x16), EPYC 7302 (4-channel DDR4), 126 GB RAM | Maya-S24, 64K context | 16.6 tokens/s | 323 tokens/s | v1.1.45 | @hugou74130 (#755) |
| **NVIDIA DGX Spark** (GB10, 121 GB unified memory) | Maya-S, 128K context | 16.5 tokens/s | ~730 tokens/s (6K prompt) | v1.1.15 | @ericoh88 (#282) |
| **RTX 4090 24 GB**, Ryzen 9 9950X3D, 192 GB DDR5, Windows 11 | Maya-L, 128K context | 16.4 tokens/s | 1371 tokens/s | v1.0.24 | @npc97 (#63) |
| **Radeon AI PRO R9700 32 GB** (gfx1201, in a KVM VM), Ryzen 9 7900 (20 vCPU), 128 GB RAM | Maya-M, 256K context | 15.6 tokens/s | 404 tokens/s (369 at 2K) | v1.1.70 | @paq85 (#1093) |
| **RTX A4000 16 GB** (power-capped at 110 W), Core i7-14700, 64 GB DDR5-5600 | Maya-XS, 256K context, a real coding session | 15.2 tokens/s (15.6 at 32K) | 573 tokens/s (21K-token prompt) | v1.1.64 | @kai-r (#999) |
| **RTX 5090 Laptop 24 GB**, Core Ultra 9 275HX, 64 GB RAM, Windows 11 (a laptop) | Maya-S24 | 14.5 tokens/s | 994 tokens/s | v1.0.30 | @klvnblst (#67) |
| **2x RTX 4060 Ti 16 GB** (PCIe 3.0 x8 each), Core i7-10700K, 128 GB DDR4, SATA SSD | UD-IQ3_XXS, 128K context | 13.0 tokens/s | 385 tokens/s | v1.1.42 | @oisee (#723) |

</details>

<details><summary><b>DeepSeek-V4.1-Flash 速度基准</b></summary>

| 机器 | 模型 | 解码 (写出回答) | 预填充 (读取提示) | 版本 | 提交者 |
| --- | --- | ---: | ---: | --- | --- |
| **8x RTX 5090 32 GB**, Xeon Gold 6530, 1 TB RAM | Maya-S, 512K context, `--parallel 4` | **184.2 tokens/s** | 2510 tokens/s | v1.1.34 | @etevrfed34-commits (#585) |
| **10x RTX 3090 24 GB** (tensor parallel 2, PCIe 4.0 x4 each, 200 W), Xeon (24 threads), 64 GB RAM | EXL3 2.9 bpw, 1M context | **97.0 tokens/s** | 2390 tokens/s (128K) | v1.1.28 | @DoktorMincs (#494) |
| **2x RTX 3090 24 GB + 1x RTX PRO 5000 Blackwell 48 GB**, EPYC 7302P, 224 GB DDR4-2666, Arch Linux | Maya-XS, 1M context, DSpark | **91.3 tokens/s** | 1344 tokens/s (716 at 2K) | v1.1.93 | @apriori (#1552) |
| **4x RTX 4090 24 GB** (350 W each), EPYC 7702, 252 GB RAM | Maya-S, 256K context, DSpark | 89.8 tokens/s | 1101 tokens/s (523 at 2K) | v1.1.74 | @morlz (#1096) |
| **RTX 6000D 85 GB** (PCIe 5.0 x16), Threadripper PRO 9965WX, 251 GB RAM | EXL3 2.9 bpw, 512K context | **89.3 tokens/s** | 1687 tokens/s (2836 at 33K) | v1.1.25 | @Ross-Yang-94 (#423) |
| **1x RTX 4090 48 GB** (PCIe 4.0 x16), EPYC 9B14, 283 GB RAM | Maya-S, 256K context | 87.9 tokens/s | 1414 tokens/s (450 at 2K) | v1.1.65 | @wangminle (#1021) |
| **2x A100-SXM4 80 GB**, Xeon Platinum 8360Y, 1 TB RAM | Maya-S, 1M context | **87.4 tokens/s** | 2084 tokens/s | v1.1.34 | @SunYong0821 (#445, #594) |
| **5x RTX 4090 24 GB** (300 W each), EPYC 7763, 504 GB RAM | Maya-S, 256K context, DSpark | 84.1 tokens/s | 1013 tokens/s (446 at 2K) | v1.1.74 | @morlz (#1096) |
| **2x RX 7900 XTX 24 GB** (tensor parallel 2, PCIe 4.0 x4 each) + **Radeon 8060S** helper (Ryzen AI Max+ 395, 128 GB), the model on a USB4 NVMe | Maya-XS (v2), 512K context, `DS4_INDEX_TC=1` | **82.5 tokens/s** | 1587 tokens/s (130K; 663 at 8K) | v1.1.50 + #801 | @pepuscz (#797) |
| **RTX PRO 6000 Blackwell 96 GB** (PCIe 5.0 x16), Ryzen 9 9950X3D, 253 GB RAM, Windows 11 | Maya-S, 256K context | 72.3 tokens/s | 1757 tokens/s | v1.1.43 | @Andrey0710 (#737) |
| **2x RTX PRO 5000 Blackwell 72 GB**, Ryzen 9 9950X3D, 249 GB DDR5 | Maya-S, 512K context | 68-71 tokens/s (prose), up to 162 (code), tuned | ~3700 tokens/s (42K) | v1.1.28 | @realsquall1980-art (#424) |
| **4x RTX 4090 24 GB** (PCIe 4.0 x16), 2x Xeon Platinum 8380, 251 GB RAM, SATA SSD | Maya-S, 256K context | **67.5 tokens/s** | 1087 tokens/s (400 at 2K) | v1.1.51 | @oscarlius |
| **1x A100-SXM4 80 GB**, Xeon Platinum 8360Y, 1 TB RAM | Maya-S, 1M context | 60.2 tokens/s | 241 tokens/s | v1.1.34 | @SunYong0821 (#594) |
| **3x Tesla V100 32 GB** (PCIe 3.0), 2x Xeon Gold 6138 | Maya-XS of 1214, 256K context, DSpark | 58.3 tokens/s | 842 tokens/s (475 at 2K) | v1.2.17 | maintainer |
| **2x NVIDIA CMP 170HX 64 GB**, EPYC 7R13, 512 GB RAM | Maya-S, 1M context | 57.4 tokens/s | 360 tokens/s (117 at 2K) | v1.1.58 | @uris-code1 (#961) |
| **4x AMD Instinct MI100 32 GB** (gfx908, PCIe 4.0 x16 each), EPYC 7402, 252 GB RAM | Maya-XS, 32K context | 51.8 tokens/s | 172 tokens/s | v1.1.22 | @nsaxploit (#396) |
| **4x RTX 3090 24 GB** (PCIe 3.0, SM clocks capped at 1500 MHz), Threadripper 1950X, 126 GB RAM | Maya-S, 256K context | 50-53 tokens/s (code), 40-43 (prose) | 947 tokens/s (10K), 1954 (90K) | v1.1.26 | @mgabor3141 (#448) |
| **2x Radeon AI PRO R9700 32 GB** (gfx1201, PCIe x16), EPYC 74F3, 512 GB DDR4 ECC, Linux, ROCm 7.2.1 | Maya-S, 512K context, FP4 KV, DSpark, `--parallel 4 --tp 2`, DMA + DSpark VRAM cap | 49.1 tokens/s (57.4 across 4 streams) | 845 tokens/s (6.7K) | v1.2.13 | @eiknarf88 (#1708) |
| **2x NVIDIA A40 48 GB** (PCIe 4.0 x16), 2x Xeon Gold 6330, 256 GB RAM, Windows Server 2022 | Maya-S, 256K context | 48.9 tokens/s (tuned) | ~660 tokens/s (3K) | v1.1.28 | @yjyz1011 (#508) |
| **2x RX 7900 XTX 24 GB** (tensor parallel 2, PCIe 4.0 x4 each) + **Radeon 8060S** helper (Ryzen AI Max+ 395, 128 GB), the model on a USB4 NVMe | turboderp EXL3 2.25 bpw, 1M context, DSpark | 48.6 tokens/s | 650 tokens/s (8K) | v1.1.56 | @pepuscz (#905) |
| **2x RTX PRO 6000 Blackwell 96 GB** (tensor parallel 2, PCIe 5.0), Core Ultra 7 270K Plus, 188 GB DDR5 | UD-Q8_K_XL, 1M context, DSpark | 48.3 tokens/s | 1245 tokens/s (3360 at 48K) | v1.1.51 | @markrussi (#819) |
| **RTX 5090 32 GB** (600 W, PCIe 5.0 x16) + **2x RTX 3090 24 GB** (about 297 W each, flat 787 mV curve), Threadripper PRO 9965WX (overclocked, 5.4 GHz on all cores), 255 GB DDR5-6400, Windows 11 | UD-Q3_K_XL, 384K context, DSpark | 47.2 tokens/s | 566 tokens/s (8K) | v1.1.76 | @kyle-see (#1242) |
| **RTX 4090 24 GB** (PCIe 4.0 x8), Ryzen 9 9950X3D, 192 GB DDR5 | Maya-XS, 64K context | 44.1 tokens/s | 539 tokens/s | v1.1.27 | @naeq (#503) |
| **4x Tesla V100 32 GB** (PCIe 3.0 x16), 2x Xeon E5-2630 v4, 504 GB RAM | Maya-S / UD-Q4_K_XL / UD-Q8_K_XL, 64K context | 44.0 / 28.6 / 29.7 tokens/s | 592 / 236 / 233 tokens/s | v1.1.49 | @HansStrupat (#785) |
| **2x RTX 4090 D 48 GB** (300 W each, PCIe 4.0 x16), EPYC 7452, 512 GB RAM | EXL3 2.9 bpw, 256K context, DSpark | 43.7 tokens/s | 1236 tokens/s (669 at 2K) | v1.1.76 | @handmade0octopus (#1006) |
| **RX 7900 XTX 24 GB** (PCIe 4.0 x4) + **Radeon 8060S** helper (Ryzen AI Max+ 395, 128 GB), the model on a USB4 NVMe | turboderp EXL3 2.25 bpw, 1M context, DSpark | 43.3 tokens/s | 371 tokens/s (8K) | v1.1.56 | @pepuscz (#908) |
| **1x L40S 48 GB** (vGPU), Xeon Platinum 8580 (a VM, 32 vCPUs), 504 GB RAM | UD-Q8_K_XL, 256K context | 43.2 tokens/s | 1862 tokens/s (174K) | v1.1.32 | @talisp (#577) |
| **AMD Radeon 8065S** (Ryzen AI Max+ PRO 495, 192 GB, 160 GB of it for the GPU), Windows 11 | orcarouter abliterated Mix-128G, 256K context, DSpark | 43.2 tokens/s | 453 tokens/s | v1.1.37 | @tobitege (#663) |
| **2x RX 7900 XTX 24 GB** (tensor parallel 2, PCIe 4.0 x4 each) + **Radeon 8060S** helper (Ryzen AI Max+ 395, 128 GB), the model on a USB4 NVMe | Maya-S, 512K context, `DS4_INDEX_TC=1` | 41.7 tokens/s (49.4 after a 130K-token prompt, cached) | 1378 tokens/s (130K; 478 at 8K) | v1.1.48 + #801 | @pepuscz (#797) |
| **4x RTX 3090 24 GB** (PCIe 4.0 x16), Threadripper PRO 3975WX, 502 GB RAM | UD-Q8_K_XL, 256K context | 37.1 tokens/s | 596 tokens/s | v1.1.50 | @bandito1 (#766) |
| **4x RX 7900 XT 20 GB** (gfx1100, `--tp 4`, tuned), 2x Xeon E5-2699C v4 (a Dell T7910), 1 TB DDR4-2400 | UD-Q4_K_XL | 35.0 tokens/s | - | v1.1.32 | @Cass67 (#566) |
| **2x Radeon AI PRO R9700 32 GB** (gfx1201, PCIe 3.0 x16 each), Xeon E5-2690 v4, 126 GB RAM | Maya-XS, 256K context | 34.0 tokens/s | 444 tokens/s | v1.1.55 | @imaginitivename (#890) |
| **2x RTX 3090 24 GB** (PCIe 4.0 x8, 270 W), Core Ultra 7 265K, 192 GB DDR5 | Maya-S, 1M context, tuned | 33.3 tokens/s | 467 tokens/s | v1.1.35 | @Jellepepe (#614) |
| **2x Tesla V100 16 GB** (PCIe 3.0 x16), 2x Xeon E5-2696 v4, 128 GB DDR3-1866 | Maya-XS (v2), 256K context, DSpark | 32.0 tokens/s | 420 tokens/s | v1.1.51 | @c200762620-max (#815) |
| **Tesla V100 32 GB** (PCIe 3.0 x16, power-capped at 150 W), Xeon E5-2680 v4, 128 GB DDR4-2400 | Maya-XS (v2) | 24.5 tokens/s | 510 tokens/s after `--calibrate` (355 before) | v1.1.61 | @wairentiun (#978) |
| **Radeon AI PRO R9700 32 GB** (gfx1201, in a Proxmox VM), Ryzen 9 7900 (20 vCPU), 126 GB RAM | Maya-XS (v2), 256K context | 23.9 tokens/s | 686 tokens/s (255 at 2K) | v1.1.65 | @paq85 (#1010) |
| **3x Tesla V100 32 GB** (PCIe 3.0 x16), 2x Xeon E5-2696 v3, 128 GB DDR3L, Windows 10 | Maya-S, 64K context | 23-26 tokens/s (long answers) | 377 tokens/s | v1.1.26 | @noahark (#450) |
| **2x RTX 2080 Ti 22 GB** (modded, PCIe 3.0 x16, power-capped at 250 W), 2x Xeon E5-2696 v4, 94 GB RAM | Maya-XS, 128K context | 23.1 tokens/s | 317 tokens/s | v1.1.36 | @NorwinYu (#659) |
| **2x RTX 4090 24 GB** (PCIe 3.0 + 4.0 x16), 2x Xeon Silver 4309Y, 188 GB RAM | Maya-XS, 64K context | 21.5 tokens/s | 573 tokens/s | v1.1.22 | @fuad00 (#393) |
| **RTX 4000 Ada 20 GB**, Xeon w7-3455, 255 GB DDR5, Windows 11 | Maya-XS, 256K context | 21.1 tokens/s | 518 tokens/s (20K) | v1.1.29 | @pietroMastro92 (#534) |
| **2x Tesla V100 32 GB** (PCIe 3.0 x8 each), Ryzen 9 5900XT, 128 GB DDR4-3200 | Maya-S, 64K context | 20.8 tokens/s | 344 tokens/s | v1.1.34 | @pirosap (#586) |
| **RX 7900 XTX 24 GB** (gfx1100, PCIe 4.0 x16), Core i7-14700KF, 63 GB RAM, ROCm 10.2 | Maya-XS, 64K context, DSpark | 18.4 tokens/s | 395 tokens/s (146 at 2K) | v1.1.46 | @Cayaf89 ([#757](https://github.com/mw00/project-maya/issues/757)) |
| **2x RTX 5060 Ti 16 GB** (PCIe 4.0 x8 each, 180 W), Threadripper 3970X, 126 GB RAM, Ubuntu Linux | turboderp EXL3 2.25 bpw, 262K context, DSpark | 18.2 tokens/s | 344 tokens/s (122 at 2K) | v1.2.10 | @dWacing (#1676) |

</details>

<details><summary><b>MiniMax-M3.1-Flash 速度基准</b></summary>

| 机器 | 模型 | 解码 (写出回答) | 预填充 (读取提示) | 版本 | 提交者 |
| --- | --- | ---: | ---: | --- | --- |
| **RTX PRO 6000 Blackwell 96 GB** (PCIe 5.0 x16), Ryzen 9 9950X3D, 253 GB RAM, Windows 11 | Maya-XS, 256K context, DSpark, refusal ablation on | **78.4 tokens/s** | 1186 tokens/s (1332 at 2K) | v1.1.64 | @Andrey0710 (#1005) |
| **RTX PRO 6000 Blackwell 96 GB** (PCIe 5.0 x16), Ryzen 9 9950X3D, 253 GB RAM, Windows 11 | Maya-S, 256K context, DSpark | **48.6 tokens/s** | 757 tokens/s | v1.1.43 | @Andrey0710 (#738) |
| **RTX 3090 24 GB + 8x RTX 5060 Ti 16 GB** (PCIe 3.0 x8 each), 183 GB RAM | EXL3 3.5 bpw, tensor parallel 4 + DSpark, 8K context | 38.2 tokens/s (code), 32.4 (prose) | - | v1.1.27 + #477 | @needmorevram (#477) |
| **1x L40S 48 GB** (vGPU), Xeon Platinum 8580 (a VM, 32 vCPUs), 504 GB RAM | Maya-S / EXL3 3.55 bpw, 256K context | 23.4 / 16.7 tokens/s | 332 / 273 tokens/s (158K) | v1.1.32 | @talisp (#577) |
| **2x RTX 3090 24 GB** (power-capped at 230 W), EPYC 7543 (a VM, 32 vCPUs), 224 GB RAM | Maya-S, 200K context, DSpark | 22.0 tokens/s (code), 18.4 (prose) | 163 tokens/s (10K) | v1.1.30 | @noonghunna (#549) |
| **AMD Radeon 8065S** (Ryzen AI Max+ PRO 495, 192 GB, 160 GB of it for the GPU), Windows 11 | Maya-S, 128K context, DSpark | 21.0 tokens/s | 139 tokens/s | v1.1.37 | @tobitege (#663) |
| **2x Tesla V100 16 GB** (PCIe 3.0 x16), 2x Xeon E5-2696 v4, 128 GB DDR3-1866 | Maya-XS, 256K context, DSpark | 14.5 tokens/s | 254 tokens/s | v1.1.51 | @c200762620-max (#816) |

</details>

<details><summary><b>Hy4-Flash 速度基准</b></summary>

| 机器 | 模型 | 解码 (写出回答) | 预填充 (读取提示) | 版本 | 提交者 |
| --- | --- | ---: | ---: | --- | --- |
| **3x Tesla V100 32 GB** (各 PCIe 3.0 x16)、2x Xeon Gold 6138、183 GB 内存 | Maya-XS / Maya-S，32K 上下文，MTP 草稿 | **88.7 / 84.2 tokens/s** | 1607 / 1566 tokens/s | v1.1.68 | 维护者 |
| **3x RX 7900 XTX 24 GB** (PCIe 3.0 x8/x16/x8)、i9-10980XE、188 GB 内存、Linux | Maya-S，32K 上下文，3 卡张量并行 | 43.9-48.2 tokens/s | 1053 tokens/s | v1.1.68 | @Antero128 (#1055) |
| **RTX 5090 32 GB** (PCIe 5.0 x16) + **RTX 4090 24 GB** (PCIe 4.0 x4 riser), Core i7-13700K, 153 GB RAM, Linux | Maya-L, 1M context, MTP drafting | 24.2 tokens/s | 376 tokens/s (212 at 2K) | v1.1.71 | @CDC6600 (#1110) |
| **RTX 4090 24 GB** (PCIe 4.0 x16), Ryzen 5 5600X, 128 GB RAM, Linux | Maya-L, 32K context | 23 tokens/s | 420 tokens/s | v1.1.71 | @lodos2005 (#1101) |
| **Tesla V100 32 GB** (PCIe 3.0 x16), Ryzen 9 7950X, 62 GB DDR5, Linux | Maya-S, 32K context, DFly2 drafting | 57.7 tokens/s | 582 tokens/s (402 at 2K) | v1.1.85 | @merbanan (#1297) |

</details>

<details><summary><b>Qwen-3.8-Flash-Next (CYBER-FROST) 速度基准</b></summary>

| 机器 | 模型 | 解码 (写出回答) | 预填充 (读取提示) | 版本 | 提交者 |
| --- | --- | ---: | ---: | --- | --- |
| **Radeon AI PRO R9700 32 GB** (gfx1201, in a KVM VM), Ryzen 9 7900 (20 vCPU), 128 GB RAM | Q5_K_M, 256K context | 31.7 tokens/s | 734 tokens/s (526 at 2K) | v1.1.70 | @paq85 (#1093) |

</details>

<details><summary><b>Inkling 2 Mini 速度基准</b></summary>

| 机器 | 模型 | 解码 (写出回答) | 预填充 (读取提示) | 版本 | 提交者 |
| --- | --- | ---: | ---: | --- | --- |
| **RX 7900 XTX 24 GB** (gfx1100), Ryzen 7 7800X3D, 32 GB RAM | unsloth UD-Q4_K_XL, 128K context | 109.1 tokens/s | 2267 tokens/s | v1.1.74 | @lazm0 (#1116) |

</details>

<details><summary><b>Ling-3.2-air 速度基准</b></summary>

| 机器 | 模型 | 解码 (写出回答) | 预填充 (读取提示) | 版本 | 提交者 |
| --- | --- | ---: | ---: | --- | --- |
| **Tesla V100 32 GB** (PCIe 3.0), 2x Xeon Gold 6138 | Maya-S, MTP drafting, FP16 cache | 107.8 tokens/s | 1823 tokens/s (1875 at 2K) | v1.1.82 | maintainer |
| **3x Tesla V100 32 GB** (PCIe 3.0), 2x Xeon Gold 6138 | Maya-S, MTP drafting, FP16 cache | 124.7 tokens/s | 3561 tokens/s (1908 at 2K) | v1.1.82 | maintainer |
| **2x Tesla V100 32 GB** (PCIe 3.0), 2x Xeon Gold 6138 | Maya-M, MTP drafting, FP16 cache | 125.5 tokens/s | 2834 tokens/s (1888 at 2K) | v1.1.82 | maintainer |
| **3x Tesla V100 32 GB** (PCIe 3.0), 2x Xeon Gold 6138 | Maya-M, MTP drafting, FP16 cache | 124.1 tokens/s | 3498 tokens/s (1893 at 2K) | v1.1.82 | maintainer |
| **3x Tesla V100 32 GB** (PCIe 3.0), 2x Xeon Gold 6138 | Maya-L, MTP drafting, FP16 cache | 127.8 tokens/s | 3383 tokens/s (1810 at 2K) | v1.1.82 | maintainer |

单卡时，Maya-S 的部分专家从内存运行。

</details>

一个 token 约等于 ¾ 个英文单词。随着对话变长，速度保持不变；启动后的最初几次回答最慢，因为缓存还在根据你的使用内容逐步填充。

## <a name="using-it"></a>使用方式

- **在浏览器里：** 聊天 (保存在你的浏览器中，支持搜索、置顶和文件夹，每个聊天可单独设置指令和思考级别，可编辑和重新生成，支持 HTML 预览)，模型与硬件的实时**监控** (细到每块 GPU 的显存都被什么占用)，可在设置中更改的上下文大小和端口，以及 **Models**：这台机器上已安装的所有模型、切换到另一个模型 (Maya 会用它重新启动)，以及每个模型的引擎设置 (上下文、GPU、草稿、图片、内存)，保存在它的 `maya-<model>.json` 中。
- **Models 页面：** 目录列出每个 Maya 模型及其大小。可以带进度条下载、加载、卸载正在运行的模型或删除模型，无需命令行。
- **Turbo：** 模型参数旁边的一个按钮，即可为该模型设置最快的配置 (贪心采样、不思考、跳过专家、最快的草稿方式)。这是用一点质量换速度；关闭后会精确恢复你原来的设置。
- **已节省：** 侧边栏的 Saved 一行会累计相同 token 若用模型自家 API (DeepSeek、Z.ai、MiniMax 或 Tencent) 会收取的费用 - Maya 从缓存复用的提示按该 API 的缓存价格计算，DeepSeek 的高峰时段按高峰价格计算 - 按模型保存在 `token-savings.json` 中；价格可在 **Settings › Savings** 中修改。
- **你的应用和编程智能体：** OpenAI 兼容 API 位于 `http://127.0.0.1:8080/v1`，Anthropic 的位于 `http://127.0.0.1:8080/v1/messages` (Claude Code：`ANTHROPIC_BASE_URL=http://127.0.0.1:8080`)。工具调用会随模型书写实时流式返回，请求时指定 (`"return_progress": true`) 还可流式返回长提示的读取进度。允许来自其他地址的网页的地址后，该网页也可以调用它 (`"cors_origins"`，[docs/SETUP.md](docs/SETUP.md#web-pages-on-another-address))。
- **Responses API：** `/v1/responses` 支持文本 / 图片对话、流式输出、函数工具调用、经模式校验的输出、可取消和重放的后台任务，以及可选的共享内存历史 (`store:true`、`previous_response_id`)。默认不保存响应。选项与限制：[docs/RESPONSES.md](docs/RESPONSES.md)。
- **模型 API：** `/api/tags`、`/api/ps`、`/api/show`、`/api/chat`、`/api/generate`、`/api/pull` 和 `/api/delete` 可让任何应用或脚本列出、加载、下载和删除模型。请求一个尚未加载的模型会切换到它，`keep_alive` 会在空闲时卸载它。`/models/load`、`/models/unload` 和 `/models/sse` 也默认开启 (`"model_management": false` 可关闭)。
- **思考：** Off、Low、High (默认) 或 Max，可在设置中或按请求指定；还有一个**思考预算**字段，设置模型在回答前最多可以思考多少个 token。
- **循环防护：** 默认开启 - 当智能体用同样的结果反复发出同一个工具调用时，会被引导走出循环。
- **图片：** 在聊天中附加，或通过任一 API 发送图片内容。除 GLM-5.3 仅文本外，每个模型都能读取图片 (各模型的安装细节：[docs/MODELS.md](docs/MODELS.md))。
- **MCP 工具：** 在配置中列出 MCP 服务器 (`"mcp_servers"`；Claude Desktop 的 `mcpServers` 块可原样使用)，网页聊天中的模型就能调用它们的工具。聊天的 **+** 菜单里有开关。具体行为见 [serve/mcp.py](serve/mcp.py)。
- **Docker：** 没有官方镜像。[docs/DOCKER.md](docs/DOCKER.md) 是基于某个发布版本构建镜像的方法。
- **从其他设备访问：** `./maya.sh --setup --host 0.0.0.0 --api-key <secret>`。务必设置密钥。
- **调优：** `./maya.sh --calibrate` 用 10-15 分钟让引擎适配你的硬件。全部设置：[docs/SETTINGS.md](docs/SETTINGS.md)。
- <a name="deepseek-engram-prompt-read-ahead"></a><a name="deepseek-conversations-kept"></a><a name="deepseek-loading-the-experts"></a>**各模型自己的选项** - GLM-5.3-Flash 的同时多请求 (`--parallel`)、长上下文和 DFlash2 草稿模型；DeepSeek 的会话保留、专家加载和 Engram 预读；MiniMax 的思考级别：[docs/MODELS.md](docs/MODELS.md)。

## <a name="what-you-need"></a>你需要什么

| | |
| --- | --- |
| **GPU** | NVIDIA，计算能力 7.0 或更高 (V100、RTX 20 及更新)：1 块，或最多 16 块共同承载模型。显存越大越快。Pascal (Tesla P40 / P100、GTX 10) 为实验性，尚未验证。**AMD：** RX 7900 XT / XTX、Radeon AI PRO R9700 / RX 9070、Strix Halo 和 Gorgon Halo (Radeon 8060S / 8065S)；RX 6800 / 6900 和 Radeon PRO V620 / W6800 尚未验证；GLM-5.3-Flash、DeepSeek-V4.1-Flash-1017 和 Hy4-Flash 在 AMD 上也能读取图片 - [docs/AMD_MAYA.md](docs/AMD_MAYA.md) |
| **内存** | 32 GB 即可运行。内存越多，能让更多专家就近存放，速度也越快 |
| **磁盘** | **一块高速 NVMe 固态硬盘**，空间足够放下模型 (GLM-5.3-Flash · Maya-XS 约 75 GB、GLM-5.3-Flash · Maya-S 约 100 GB、GLM-5.3-Flash · Maya-L 约 160 GB、DeepSeek V4.1 1214 · Maya-XS 约 283 GB、DeepSeek V4.1 1017 · Maya-S 约 350 GB、1017 的 unsloth Q8 GGUF 约 470 GB、MiniMax M3.1 · Maya-XS 约 95 GB、Hy4-Flash · Maya-XS 约 110 GB、MiniMax-M3.1-Flash 的 EXL3 量化约 200 GB)，外加它的图片编码器 (1.1 GB)。不能用机械硬盘 |
| **系统** | Linux (x86-64；最好带 AVX2 的 CPU)、NVIDIA 驱动、CUDA 12.x (CUDA 13 适用于 RTX 20 及更新，不适用于 V100 或 Pascal)、g++、Python 3.10+。Windows 10/11：[docs/WINDOWS.md](docs/WINDOWS.md)。不支持 WSL2。AMD：ROCm 7 |

安装程序会检查以上所有项目，对缺少的内容打印出确切的命令，并且不会在系统范围内安装任何东西。

## <a name="install"></a>安装

运行[快速开始](#quick-start)中的两条命令并回答几个问题 (按 Enter 即采用推荐选项)。安装程序会在开始每次下载前先展示内容，一次性构建所有内容 (除下载外需要 20-40 分钟)，并**启动模型**。然后打开 `http://127.0.0.1:8080`。Ctrl+C 停止，`./setup.sh` 可立即重新启动。

- **Windows：** 用 `START-MAYA.bat` 代替 `./setup.sh` - 见 [docs/WINDOWS.md](docs/WINDOWS.md)。
- **AMD：** [docs/AMD_MAYA.md](docs/AMD_MAYA.md)。
- **Apple Silicon 的 Mac (实验性，仅 GLM-5.3-Flash)：** `./maya.sh --backend metal` (在 Mac 上，`./maya.sh` 会自动选择 Metal) - 见 [docs/METAL.md](docs/METAL.md)。已在 GitHub 的 Mac 上构建并做过单元测试，但我们还没有用真实模型测试过 (我们没有 Mac)：如果你运行了它，请在 issue 中告诉我们结果。
- **Intel Arc（预览）：** 一块独立 Arc 显卡（A 系列或 B 系列，8 GB 或更多显存）可以运行 Inkling 2 Mini 和 Qwen4-35B-A3B；GLM-5.3-Flash · Maya-XS、Hy4-Flash · Maya-XS 和 DeepSeek V4.1 1214 · Maya-XS (`--model deepseek-1214-maya-xs`) 为实验性支持。支持 Windows，或通过 WSL2 的 Linux；`START-MAYA.bat` / `./setup.sh` 会自动选择它（`--backend intel`）。需要 Intel 的 oneAPI DPC++/C++ 编译器；不支持 Intel 核显。详见 [CHANGELOG.md](CHANGELOG.md) 中 v1.1.90、v1.1.93、v1.1.94 和 v1.2.1 的条目。Intel 上的 DeepSeek (自 v1.2.17 起)：Maya 自己的引擎运行 1214 的 Maya-XS GGUF，支持 Windows 和 WSL2，我们在一块 Arc B580 上测试过，两者的 greedy 回答相同；其他 DeepSeek 文件目前仍需 NVIDIA 或 AMD GPU - 见 [docs/INTEL_ARC.md](docs/INTEL_ARC.md)。
- **更新：** 页面的 **Settings › About and updates**，或 `git pull` 后运行 `./setup.sh`。不会重新下载模型。
- **用其他方式下载的模型文件** (下载管理器、另一台电脑、Hugging Face 缓存)：`./maya.sh --import-model FOLDER` 会按大小和校验和在 FOLDER 中找到 Maya 的文件 (不管叫什么名字)，并移到正确位置 (FOLDER 在另一个盘上时用 `--copy`；原文件保留)。不匹配的文件不会被动。
- **所有选项** (GPU、上下文、你已有的模型文件夹、远程访问等)：[docs/SETUP.md](docs/SETUP.md)。

> **启动需要几分钟：** 引擎会为专家层锁定大部分空闲内存 (除了约 6 GB 以外的全部)，所以 Maya 运行期间其他程序可用的内存很少。

## <a name="something-went-wrong"></a>出问题了？

在回答变慢或出现错误之后，立即运行 **`./maya.sh --report`** (Windows：`START-MAYA.bat --report`)，并把生成的 `maya-report.txt` 附到 [GitHub issue](https://github.com/mw00/project-maya/issues) 上。其中包含你的硬件、你的安装设置和引擎的速度日志；不会自动发送到任何地方。引擎自己的日志是 Maya 文件夹中的 `maya-<model>.log`。

- **构建中止** ("nvcc ... cannot build for these GPUs"、"unsupported GNU version"，或缺少 `cuda_profiler_api.h` / `nvtx3/nvToolsExt.h`)：每种情况的解决办法见 [docs/SETUP.md](docs/SETUP.md#if-the-build-fails)。
- **很慢，而且固态硬盘一直忙：** 空闲内存不够放专家。关闭一些程序或增加内存。
- **Windows：回答突然慢了好几倍：** 显卡太满，Windows 把显存挪到了内存。多留出一些：`START-MAYA.bat --setup --vram-reserve-mib 2048` ([专家池的大小](docs/SETTINGS.md#the-expert-pools-size))。
- **Windows 上的 Strix Halo / Gorgon Halo：其他程序内存不足，或安装程序提示页面文件问题：** 按安装程序打印的大小设置页面文件 ([docs/AMD_MAYA.md](docs/AMD_MAYA.md))。
- **下载中断了：** 再次运行 `./maya.sh`，它会从中断处继续。
- **端口 8080 被占用：** Maya 已经在运行，或者用 `--port 8081` 再启动一个。Settings > Port 可以永久把 Maya 移到另一个端口 (它会在新端口重新启动)。

## <a name="support"></a>支持

Project Maya 免费且开源。每个版本在发布前都会在我们自己的 NVIDIA 和 AMD 机器上测试 (Mac 支持目前只在 GitHub 的虚拟 Mac 上测试)，赞助用于购买这些测试硬件 (当前目标：50 位月度赞助者，用于购置一台真正的 Mac 和新的 GPU，让 Maya 在更多硬件上运行良好)、制作新的量化版本和模型，以及更快地修复问题。如果 Maya 帮你省下了云服务账单，请考虑拿出其中的一小部分来赞助 - 谢谢！

<p align="center"><a href="https://github.com/sponsors/mw00"><img src="https://img.shields.io/badge/Sponsor_on_GitHub-ea4aaa?logo=githubsponsors&logoColor=white&style=for-the-badge" alt="Sponsor on GitHub" height="40"></a>
<a href="https://buymeacoffee.com/peasantsmith"><img src="https://img.shields.io/badge/Buy_me_a_coffee-FFDD00?logo=buymeacoffee&logoColor=black&style=for-the-badge" alt="Buy Me A Coffee" height="32"></a><br>
<b>Maya 对所有人免费开放。成为赞助者能帮助它一直走下去，也用于购买每个版本测试所用的硬件。谢谢！</b></p>
<p align="center">
<img src="https://cdn.simpleicons.org/dash/008DE4" alt="Dash" title="Dash" height="20" align="top"> <code>Xqp3JtJhCoRvGt8TXpyvS9qvukFGp5EPqd</code><br>
<img src="https://cdn.simpleicons.org/bitcoin/F7931A" alt="Bitcoin" title="Bitcoin" height="20" align="top"> <code>3BCPYKcCSm4VdjUiRPbxGatqCP9h3bo61f</code><br>
<img src="https://cdn.simpleicons.org/ethereum/627EEA" alt="Ethereum" title="Ethereum" height="20" align="top"> <code>0xE083E8e8eAb2E899F84c4488A0B6a8e522841Cc2</code>
</p>

欢迎提交速度报告、错误报告和 pull request：[CONTRIBUTING.md](CONTRIBUTING.md) 说明了最有帮助的方式。

## <a name="credits-and-license"></a>致谢与许可证

- **人员：** Project Maya 由 Peasant Smith ([@mw00](https://github.com/mw00)、[X](https://x.com/PeasantSmith)) 创建并主导，他拥有该项目、其名称和 Maya 模型。[@needmorevram](https://github.com/needmorevram) ([X](https://x.com/needmorevram)) 是共同维护者，贡献了主要功能：DFlash2 草稿、EXL3 支持、KV 流式传输、会话检查点、层拆分搜索、专家画像和 CPU 专家内核，以及为 `maya-ds4` 贡献的 3.5 位 EXL3 选项、4 / 8 块 GPU 上的张量并行和多线程的专家缓存交换 (#276)。同时感谢所有贡献代码和速度报告的人 ([贡献者](https://github.com/mw00/project-maya/graphs/contributors))。
- **基于 [ggml / llama.cpp](https://github.com/ggml-org/llama.cpp)** (MIT License，Copyright (c) 2023-2026 The ggml authors)：量化格式、CPU 点积以及提示处理路径的 MMQ 内核，均由固定的提交构建 (`third_party/ggml/LICENSE`)。
- **起步于 [Strata](https://github.com/Niko1221/Strata)** (MIT License，Copyright (c) 2026 Niko1221 and the Strata contributors)。
- **EXL3 支持**遵循 [exllamav3](https://github.com/turboderp-org/exllamav3) 的格式、码本、CPU 专家内核和分块的张量核心解码 (MIT License，Copyright (c) 2025 Turboderp；`third_party/exllamav3/LICENSE`)。**DFlash2 草稿模型的前向计算**遵循 [beellama.cpp](https://github.com/Anbeeld/beellama.cpp) 的实现 (MIT License，Copyright (c) 2023-2026 The ggml authors、Anbeeld；`third_party/beellama.cpp/LICENSE`)。
- 模型：[GLM-5.3-Flash](https://huggingface.co/zai-org/GLM-5.3-Flash) 来自 zai-org (MIT)；Maya 的量化版本和图片编码器文件由 zai-org 公开发布的权重制作，沿用其许可证。[DeepSeek-V4.1-Flash-1214](https://huggingface.co/deepseek-ai/DeepSeek-V4.1-Flash-1214) 来自 DeepSeek (MIT)；Maya 的量化版本、其 n-gram 表、草稿模型和视觉塔由 DeepSeek 公开发布的权重制作，沿用其许可证；其他 1214 GGUF 选项来自 [unsloth](https://huggingface.co/unsloth/DeepSeek-V4.1-Flash-1214-GGUF)。[DeepSeek-V4.1-Flash-1017](https://huggingface.co/deepseek-ai/DeepSeek-V4.1-Flash-1017) 来自 DeepSeek (MIT)；Maya 的量化版本、其 Engram 表和草稿模型由 DeepSeek 公开发布的权重制作，沿用其许可证；视觉塔来自 DeepSeek 的检查点，GGUF 选项来自 [unsloth 的 GGUF](https://huggingface.co/unsloth/DeepSeek-V4.1-Flash-1017-GGUF)，EXL3 选项来自 turboderp ([2.25 bpw](https://huggingface.co/turboderp/DeepSeek-V4.1-Flash-1017-exl3/tree/2.25bpw)) 和 LibertAIDAI ([2.9](https://huggingface.co/LibertAIDAI/DeepSeek-V4.1-Flash-1017-EXL3-2.9bpw) 和 [3.5 bpw](https://huggingface.co/LibertAIDAI/DeepSeek-V4.1-Flash-1017-EXL3-3.5bpw))。可选的 DFlash2 草稿模型 ([GLM-5.3-Flash-DFlash2-GGUF](https://huggingface.co/Anbeeld/GLM-5.3-Flash-DFlash2-GGUF)，作者 Anbeeld) 采用 CC BY-NC-ND 4.0，仅限非商业使用，只有在你选择时才会下载。
- 仪表盘的字体：Outfit (SIL Open Font License 1.1，`serve/web/fonts/OFL.txt`)；图标：[Lucide](https://lucide.dev) (ISC License，`serve/web/LICENSE.lucide.txt`)；UI 库：[Preact](https://preactjs.com) (MIT License) 和 [htm](https://github.com/developit/htm) (Apache License 2.0)，连同它们的声明一起打包在 `serve/web/preact.js` 中。
- Maya 以 [MIT License](LICENSE) 开源；[LICENSE](LICENSE) 和 `third_party/` 中的声明会随每份副本保留。

**唯一的例外**是 Qwen4 引擎 —— `src/qwen4moe/`、其测试、工具和文档、`tools/qwen4moe_*.py`、`tools/test_qwen4moe_*.py` 以及 `cmake/qwen4moe.cmake` —— 它采用 **Project Maya Attribution License 1.0**（SPDX 标识符 `LicenseRef-Maya-Attribution-1.0`）：*Qwen4 engine by Peasant Smith / Project Maya - https://github.com/mw00/project-maya*。它不是 MIT 许可证，基于它构建的程序必须显示该声明。[LICENSES.md](LICENSES.md) 列出了每个路径及其许可证。

---

*本译文仅供参考。英文版 [README.md](README.md) 为准，且可能比本译文更新。*
