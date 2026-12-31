# OpenWSG 算力守护固件（`v1.0.0`）

[English](README.md) | 简体中文

`openwsg-acceld` 是运行在 Waves SoundGrid 服务器旁的独立 Linux 算力守护进程。它用于把 OpenWSG 音频插件中的重型 DSP 或神经网络推理从硬实时音频回调里卸载出来，交由独立隔离的物理 CPU 核或异步 GPU 后端处理，整个过程不修改原厂 SoundGrid 混音引擎、路由系统和全局延迟补偿（PDC）。

相比让每个插件各自在音频进程里私自起后台线程（容易与原厂实时音频线程抢核、抢缓存甚至拖垮整台调音台），本守护进程将所有计算线程、内存锁定（`mlock`）、模型权重和 GPU 运行时统一收敛到独立进程中管理。

> **当前状态：** 早期版本（`v1.0.0`），仍在持续开发中，守护进程、共享内存协议与实机标定流程尚未稳定，实机硬件覆盖面仍然有限，暂不建议直接用于关键现场演出。欢迎提交 PR、反馈问题，尤其欢迎在真实 SoundGrid 服务器、不同 CPU 平台与 GPU 后端上协助测试。
>
> **范围声明：** 本仓库仅包含外部算力守护进程（`openwsg-acceld`）、Pure-SHM v3 传输层、引擎动态加载器、模型打包与配额标定工具及 systemd 部署脚本，**不包含**任何绕过、破解或规避 Waves / eMotion LV1 / SuperRack / SoundGrid Server 授权验证、激活或 DRM 的代码，也不包含原厂专有固件镜像。

## 架构设计

```text
SoundGrid 服务器实时音频线程（SCHED_FIFO，专属音频物理核）
  └── OpenWSG 插件（XLMC / XLAV）
        - 音频回调内零线程、零堆分配、零系统调用
        - 加载期一次性锁死后端路由（wsg_backend_route.h）
        - 无锁 SPSC 共享内存邮箱与代际隔离槽位访问
                      │
                      │  /dev/shm/openwsg_accel_v3（Pure-SHM v3）
                      │  6,557,696 字节 | 80 槽位 | 64 字节对齐
                      │  4 KiB 请求 / 16 KiB 回复透明载荷
                      ▼
openwsg-acceld（SCHED_OTHER，独立调度核 + 独立工作 P-Core）
  ├── 多引擎注册表（engines.json，1..16 个引擎，SHA-256 校验 .so 与 mlock 锁定 WSGM 模型）
  ├── EDF 截止时间调度器（统一整板 total_cost_units 预算，500 ms 认领租约与孤儿回收）
  └── 可加载算力引擎（Engine ABI v2）
        ├── CPU 批处理引擎（.so，隔离 AVX2/FMA 工作线程）
        └── 异步 GPU 引擎（.so，非阻塞 submit_batch / poll_completed）
```

核心设计原则：

- **绝不抢占原厂音频线程**：启动时主动切换为 `SCHED_OTHER`，并将调度线程与工作线程绑定到独立物理核，避免与原厂 `SCHED_FIFO` 音频线程争抢 CPU。
- **100% 插件无关**：守护进程本身不编译任何插件算法或模型，所有推理逻辑由插件侧独立提供符合 `wsg_accel_engine_v2` 的 `.so` 与 `WSGM` 模型包，通过 `engines.json` 动态加载。
- **故障安全退化**：守护进程未启动、异常退出、重启或配额满载（`NoQuota`）时，音频插件保持无锁运行，按策略冻结安全系数或走等延迟干声旁通，绝不阻塞音频服务器。

## 主要功能

- **Pure-SHM v3 传输层（`include/wsg_compute_abi.h`）**：定长 `6,557,696` 字节共享内存、80 槽位、64 字节对齐，4 KiB 请求 / 16 KiB 回复透明载荷；使用单 64 位原子 CAS 合并管理代次、pin 计数与 8 状态生命周期（`FREE`、`CLAIMING`、`REQUESTED`、`RESERVED`、`ACTIVE`、`SUSPENDED`、`REVOKING`、`QUARANTINED`），支持 500 ms 孤儿租约回收。
- **多引擎注册表与 Engine ABI v2（`wsg_accel_engine_v2`）**：从 `engines.json` 同时加载 1..16 个引擎，加载前对 `.so` 和模型包强制校验 SHA-256；支持同步 CPU 批处理与非阻塞 GPU 异步接口（`submit_batch` / `poll_completed`，覆盖 `CPU`、`CUDA`、`ROCM`、`VULKAN`、`ORT`）。
- **GPU 优先自动路由（`WSG_BACKEND_AUTO`）**：插件按引擎 ID 与模型摘要申请算力而无需硬编码硬件；守护进程在加载期自动优先匹配 GPU 引擎、无 GPU 时匹配 CPU 引擎，槽位生命周期内不再切换。
- **整板算力点数配额与 Ed25519 实机标定**：`--calibrate` 在目标硬件上压测 8–64 路延迟红线并生成带 Ed25519 签名的 `board_quota.json`，按 `total_cost_units` 准入，超额新通道直接返回 `NoQuota` 保护已在播通道；Mute / Bypass 通道保留已分配配额但不消耗推理算力。
- **内容寻址模型存储（`WSGM` v1）**：`--pack` 将模型权重打包为不可变 `<sha256>.wsgm` 文件，启动期验签并用 `mlock` 锁定至物理内存，运行期零磁盘 I/O。
- **最小动态依赖与对称 P-Core 部署**：静态链接 `libstdc++`、`libgcc` 与 `libcrypto`（动态依赖仅限 `libc.so.6`、`libm.so.6`、`ld-linux-x86-64.so.2`）；附带 `deploy/openwsg-acceld-prepare.sh` 与 systemd 单元，自动跳过 SMT 超线程切分物理核、检测并警告在线 E-Core，并在首次启动或配置变动时自动完成标定。

## 编译与验证

需要 Linux x86-64，GCC 13+（或 Clang 18+）、OpenSSL 3 开发库、`pkg-config` 与 `make`：

```sh
sudo apt-get install -y build-essential libssl-dev zlib1g-dev libzstd-dev pkg-config clang

# 编译守护进程（build/openwsg-acceld）
make -j4

# 运行 Release 全量测试套（自检、WSGM 存储、对抗注入、控制租约、EDF 调度、seccomp 集成测试）与符号门禁
make -j4 test symbols

# 与 openwsg/wpapi-sdk 逐字节核对共享 ABI 头文件
make wire ABI_DIR=/path/to/wpapi-sdk/include/native

# Sanitizer 回归测试
make -j4 test CXX=clang++ SANITIZE=address,undefined
make -j4 test CXX=clang++ SANITIZE=thread
```

运行包含 `mlock` 的测试需要 `RLIMIT_MEMLOCK >= 32 MiB`（例如 `prlimit --pid $$ --memlock=33554432:33554432`）。

## 命令行用法

```text
openwsg-acceld --self-test [--engine SO]
openwsg-acceld --pack MODEL_DIR STORE
openwsg-acceld --keygen PRIVATE_PEM PUBLIC_PEM
openwsg-acceld [--calibrate --private-key PEM | --verify] \
               (--engines MANIFEST | --engine SO [--engine-sha256 HEX] --model SHA.wsgm [--cost-units N]) \
               --quota JSON --public-key PEM \
               [--arena PATH] [--workers N] [--cpu-affinity LIST|0xMASK] [--dispatch-cpu N]
```

- `--pack MODEL_DIR STORE`：将模型目录打包为内容寻址的 `<sha256>.wsgm` 文件。
- `--keygen PRIVATE PUBLIC`：生成用于签名 `board_quota.json` 的 Ed25519 密钥对。
- `--calibrate --private-key PEM`：在实机上压测 8–64 路延迟红线并写入签名后的 `board_quota.json`。
- `--verify`：核验 `board_quota.json` 与当前 `engines.json` 摘要及绑核配置是否匹配。

### `engines.json` 格式

```json
{
  "schema": 1,
  "total_cost_units": 64,
  "engines": [
    {
      "id": "example.ai.mode_a.gpu",
      "engine_path": "/opt/openwsg/engines/example_gpu_engine.so",
      "engine_sha256": "<64位十六进制SHA256>",
      "model_path": "/opt/openwsg/models/<64位十六进制SHA256>.wsgm",
      "model_sha256": "<64位十六进制SHA256>",
      "cost_units": 1,
      "max_lanes": 64,
      "workers": 1,
      "device_index": 0
    }
  ]
}
```

相对路径的 `engine_path` 与 `model_path` 按 `engines.json` 所在目录解析；`cost_units`、`max_lanes`、`workers` 填 `0` 时沿用引擎 vtable 或命令行默认值。

## Systemd 部署（对称 P-Core 基线）

建议在 BIOS 中关闭 E-Core，以对称 P-Core 运行。启动前 `deploy/openwsg-acceld-prepare.sh` 会检查 `/sys/devices/cpu_atom/cpus`（若在线则输出警告），自动按物理主核切分原厂音频核、1 个调度核与最多 8 个计算工作核，并在首次启动或配置变动时自动执行标定。

```sh
sudo useradd --system --no-create-home --shell /usr/sbin/nologin openwsg
sudo install -m 0755 build/openwsg-acceld /usr/local/bin/openwsg-acceld
sudo install -m 0755 deploy/openwsg-acceld-prepare.sh /usr/local/libexec/openwsg-acceld-prepare.sh
sudo install -m 0644 deploy/openwsg-tmpfiles.conf /etc/tmpfiles.d/openwsg.conf
sudo install -m 0644 deploy/openwsg-acceld.service /etc/systemd/system/openwsg-acceld.service

# 放置 /etc/openwsg/engines.json 及引用的 .so / .wsgm 文件后启动：
sudo systemd-tmpfiles --create /etc/tmpfiles.d/openwsg.conf
sudo systemctl daemon-reload
sudo systemctl enable --now openwsg-acceld.service
```

自定义覆盖项（`OPENWSG_SGS_CORES`、`OPENWSG_DISPATCH_CPU`、`OPENWSG_WORKER_CPUS`、`OPENWSG_AUTO_KEYGEN=0`、`OPENWSG_ARGS`）可写入 `/etc/openwsg/acceld.conf`。

## 目录结构与配套仓库

- `include/` — 共享 Pure-SHM v3 与 Engine ABI v2 头文件（权威源位于 `openwsg/wpapi-sdk`），以及无锁客户端辅助头（`rt_claim.hpp`、`rt_client.hpp`）。
- `src/` — 守护进程入口（`acceld_main.cpp`）、共享内存管理、EDF 调度器、SHA-256 引擎加载器、`engines.json` 注册表、`WSGM` 模型存储、Ed25519 签名与标定器。
- `deploy/` — `openwsg-acceld-prepare.sh`、`openwsg-acceld.service`、`openwsg-tmpfiles.conf`。
- `tests/` — ABI 布局、模型存储、对抗注入、租约控制、EDF 调度、真实进程 `seccomp` 集成测试及模拟 CPU/异步 GPU 引擎。

OpenWSG 配套开源仓库（`v1.0.0`，`GPL-3.0-or-later`）：**`openwsg/wpapi-sdk`**、**`openwsg/wpapi-plugin-template`**、**`openwsg/wpapi-marketplace`**。

## 参与贡献与硬件测试

当前仍在持续开发与硬件验证阶段，实机长稳与多卡 GPU 实测样本还很少。欢迎提交 PR、实机延迟与长稳压测数据或部署脚本改进；提交前请确保 `make -j4 test symbols`、ASan/UBSan 与 TSan 全部通过。

## 许可证

采用 **GPL-3.0-or-later** 开源协议，完整条款见 [LICENSE](LICENSE)。

*Waves*、*SoundGrid*、*eMotion LV1* 与 *SuperRack* 为 Waves Audio Ltd. 的商标。本项目为独立开源项目，与 Waves Audio Ltd. 无关联或背书关系。
