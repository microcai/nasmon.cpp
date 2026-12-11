# nasmon

一个用于 NAS 的轻量系统监控服务，作为 netdata 的极简替代品。

单进程、单线程、全协程：从 procfs/sysfs 采集指标，必要时 `fork+exec` 调用 `zpool` / `smartctl`（不经过 shell），把采样写入按天切分的自有二进制文件，并通过 Boost.Beast 提供零外部依赖的 Web 仪表盘、JSON API 和 WebSocket 增量推送。

## 特性

- **单线程单事件循环**：C++23 协程（Boost.Cobalt）+ Asio io_uring，没有工作线程
- **增量推送**：一个采集批只序列化一次，经 `feed` 非阻塞分发给所有 WebSocket 订阅者；慢客户端只会丢自己的帧，不会拖慢采集
- **实体级记录流**：每条记录 = 一个 series 的一个采样点，series = (类型, 实体, 来源)，如 `io:sda`、`net:eno1`、`temp:sda:hwmon`、`smart_temp:sda:smart`、`smart_health:sda:smart`、`zfs:tank`。同一实体、不同关注信息（温度 / 健康度 / …）拆成不同记录类型；同一记录内部该实体的相关字段打包在一起（io 一条含 rd/wr/util）
- **差值语义**：累计计数器（cpu jiffies、net/io 字节、nfsd 计数）在采集器内保留原始值，内存与落盘只存两次采集之间的**差值**；速率 = 差值 / Δts。启动后第一拍只建立基线，第二拍起才有记录
- **独立采样周期**：CPU/内存/网络/磁盘、进程 Top-N、hwmon 温度、ZFS、NFS、smartctl 各自按节奏采集，慢源（smartctl/zpool）不阻塞快源
- **SMART 磁盘健康**：每盘一次 `smartctl -A -H` 同时解析温度与健康度（SMART 总判、通电时长、重分配/待决/不可修复扇区、NVMe 磨损与备用空间、介质错误）；USB 桥自动重试 `-d sat`
- **双源温度去重**：同一块盘的 `temp`（hwmon/drivetemp）与 `smart_temp`（smartctl）各存一条记录，查询时按来源优先级 hwmon > smart 去重
- **NFS 服务监控**：读取内核 nfsd 统计（线程/请求/读写操作/回复缓存/陈旧句柄/RPC 错误/线程池排队压力）并列出 NFSv4 客户端会话，纯 procfs，无需 fork
- **systemd 容器/虚拟机状态**：通过 system bus 调用 `org.freedesktop.machine1`（systemd-machined），列出已注册的 machine 并采集 `State`/`Class`/`Leader`/`Timestamp`，每个 machine 一条 `machine` 记录；连接在后台线程建立（失败按 5s/30s/1min 重试），`co_await dbus.connection()` 就绪后再采集，XML 生成的代理方法可直接 `co_await`
- **按天存储**：`/var/cache/nasmon/YYYYMMDD.nm`（UTC 日），可丢弃、可裁剪，内存 ring 保留近期数据供查询；版本不符的旧文件直接截断重写
- **温度按盘位展示**：结合 udev `/dev/disk/by-bay`，`sdX` 会显示成 `exp-0-disk-N` 硬盘笼盘位
- **零前端依赖**：`www/` 里是纯 HTML/CSS/JS + Canvas，无外部 CDN

## 架构

```mermaid
flowchart LR
    subgraph collectors["采集协程（各自独立周期，拆成实体级记录）"]
        A1["collect_fast<br/>cpu busy% / ram<br/>每 NIC 一条 net<br/>每盘一条 io（差值）"]
        A2["collect_proc<br/>进程 Top-N"]
        A3["collect_temp<br/>hwmon 每传感器一条"]
        A4["collect_zfs<br/>每池一条"]
        A5["collect_nfs<br/>计数器差值 + 客户端"]
        A6["collect_smart<br/>每盘: smart_temp<br/>+ smart_health"]
    end

    FS["procfs / sysfs"]
    EXT["zpool / smartctl<br/>fork+exec + 异步管道"]
    PREV["采集器内存基线<br/>累计计数器原值"]

    FS --> A1
    FS --> A2
    FS --> A3
    FS --> A5
    EXT --> A4
    EXT --> A6
    PREV -.基线→差值.-> A1
    PREV -.-> A5

    A1 --> FD["feed<br/>一次序列化，多订阅者"]
    A2 --> FD
    A3 --> FD
    A4 --> FD
    A5 --> FD
    A6 --> FD

    A1 --> ST["store 聚合<br/>内存 ring + series 注册表<br/>+ 写队列"]
    A2 --> ST
    A3 --> ST
    A4 --> ST
    A5 --> ST
    A6 --> ST

    FD --> WS["ws 会话<br/>推送扁平记录数组"]
    ST --> Q["查询层<br/>按 series 降采样<br/>hwmon/smart 温度去重"]
    Q --> HTTP["HTTP API<br/>/api/meta /current /history"]
    WS --> WEB["浏览器 dashboard"]
    HTTP --> WEB
    ST --> U["io_uring stream_file<br/>/var/cache/nasmon/YYYYMMDD.nm"]
```

### 一次采样到浏览器的路径

```mermaid
sequenceDiagram
    autonumber
    participant S as 采集协程
    participant F as feed
    participant W as ws 会话
    participant B as 浏览器
    participant ST as store
    participant D as 磁盘文件

    B->>W: GET /ws（HTTP Upgrade）
    W-->>B: hello {version:3, meta}
    loop 每个采样周期
        S->>F: publish(实体级记录批)（不挂起）
        F->>W: on_sample(共享只读帧)
        W->>B: 推送 JSON 记录数组（只保留最新帧）
        S->>ST: submit(batch)（同步入队 + series 注册）
        ST->>D: 写协程逐条追加（io_uring）
    end
    B->>W: {"type":"cmd","action":"ping","id":1}
    W-->>B: {"type":"ack","id":1,"result":{...}}
    Note over B: 断线重连后<br/>/api/meta 拉 series 清单<br/>/api/history 按 series 分组补齐历史
```

### 进程生命周期

```mermaid
stateDiagram-v2
    [*] --> 初始化 : co_main 解析参数
    初始化 --> 运行中 : gather(采集 ×6, 写协程, HTTP)
    运行中 --> 停机 : SIGTERM / SIGINT
    停机 --> [*] : 取消传播，关闭全部连接，释放 store/feed
```

## 目录结构

```
src/
  main.cpp     参数解析、采样任务编排、gather 生命周期管理
  sample.hpp/.cpp  数据模型（series = 类型/实体/来源）+ v3 二进制编解码 + JSON 输出
  collect.hpp/.cpp procfs/sysfs 采集，zpool/smartctl 异步 fork+exec
  dbus.hpp/.cpp    共享 system bus 连接 + asio/cobalt 事件循环 pump
  machine.hpp/.cpp systemd-machined 客户端（复用 dbus_bus 连接）
  store.hpp/.cpp   内存 ring、按天文件写入/读取、历史降采样
  feed.hpp/.cpp    WebSocket 扇出（一次序列化，多订阅者）
  http.hpp/.cpp    Beast HTTP 服务器、静态文件、JSON API、WS 升级
  ws.hpp/.cpp      WebSocket 会话：推送协程与命令读取协程竞速
dbus/            org.freedesktop.machine1.xml（裁剪版 IDL，标注 awaitable）
www/            仪表盘（index.html / app.js / style.css）
nasmon.service   systemd 单元示例
```

## 构建

依赖：

- C++23 编译器（`std::format`，建议 GCC 13+）
- CMake ≥ 3.20、Ninja
- `liburing`
- 系统安装的 `sdbus-c++` ≥ 2.4（CMake Config package；需要其 `sdbus::Awaitable`）
- 系统安装的 `sdbus-c++-xml2cpp`（构建时从 `dbus/*.xml` 生成代理头）
- 仓库自带的 Boost 1.92（`third_party/boost_1_92_0`，构建时只编译 cobalt/asio）

```bash
cmake -S . -B build -GNinja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

> 为什么自带 Boost：系统预编译的 `libboost_cobalt.so` 未开启 `BOOST_ASIO_HAS_IO_URING`，其调度器只驱动 epoll，io_uring 提交的异步操作无人完成，首个异步操作会永久挂起。本项目强制 `BOOST_ASIO_HAS_IO_URING=1` 并禁用 EPOLL，用源码构建的调度器同时启用 `stream_file` 异步文件 IO。

## 运行

```bash
./build/nasmon --port 8787 --web-dir ./www --data-dir /var/cache/nasmon
```

然后打开 `http://<host>:8787/`。

| 参数 | 默认值 | 说明 |
| --- | --- | --- |
| `--port` | `8787` | HTTP 监听端口 |
| `--web-dir` | `./www` | 静态文件目录 |
| `--data-dir` | `/var/cache/nasmon` | 数据文件目录（可丢弃缓存） |
| `--interval` | `5` | CPU/内存/网络/磁盘采样周期（秒，1..3600） |
| `--proc-every` | `10` | 进程 Top-N 周期（秒） |
| `--temp-every` | `30` | hwmon 温度记录周期（秒） |
| `--zfs-every` | `30` | `zpool list` 周期（秒） |
| `--nfs-every` | `15` | nfsd 统计与 NFSv4 客户端列表周期（秒） |
| `--smart-every` | `60` | smartctl 周期（秒）：每盘一次调用同时产出温度 + 健康度记录 |
| `--machine-every` | `15` | systemd-machined 容器/虚拟机状态周期（秒） |
| `--keep-days` | `30` | 数据文件保留天数，`0` 表示不清理 |
| `--top-n` | `8` | 进程 Top-N 数量 |

## HTTP / WebSocket 接口

| 方法 | 路径 | 说明 |
| --- | --- | --- |
| GET | `/api/meta` | 主机信息 + **全部 series 清单**（`key/kind/entity/display/source`），前端据此画曲线与图例 |
| GET | `/api/current` | 每个 series 的最新记录（JSON 数组，已去重） |
| GET | `/api/history?seconds=N&points=M&kind=T` | 最近 N 秒历史，**按 series 分组**、每组独立降采样到约 M 点；`kind` 可选过滤（`temp`/`io`/…） |
| GET | `/ws` | WebSocket：记录推送 + 控制命令 |
| GET | `/<path>` | `web_dir` 下的静态文件（拒绝 `..`） |

记录 JSON 统一为 `{"type":"io","entity":"sda","source":"procfs","ts":1700000000,"data":{...}}`。`type` 取 `cpu/ram/net/io/temp/zfs/proc/nfs/smart_temp/smart_health/machine`；`cpu/ram/proc/nfs` 是系统级记录（无 `entity`），其余每实体一条。差值类字段（`net.rx/tx`、`io.rd/wr/io_ticks`、nfs 计数器）是相邻两次采集的**原始差值**，速率 = 差值 / Δts 由前端计算。

`/api/history` 响应形状：

```json
{
  "io:sda:procfs": {"kind":"io","entity":"sda","display":"exp-0-disk-1 sda","source":"procfs",
                    "points":[{"ts":1700000000,"data":{"rd":0,"wr":128,"io_ticks":3}}, ...]},
  "cpu": {"kind":"cpu","source":"procfs","points":[...]}
}
```

WebSocket 协议：

- 建连后服务端先发一帧 `{"type":"hello","version":3,"meta":{...}}`
- 之后每个采样周期推送一帧 JSON 记录数组（扁平，含 `entity/source`）；客户端处理不过来时只会丢失中间帧（仅保留最新帧）
- 客户端命令帧：`{"type":"cmd","id":1,"action":"ping"}`，返回 `{"type":"ack","id":1,"ok":true,"result":{"now":...,"interval":5}}`
- 错误返回 `{"type":"error","id":...,"code":"...","message":"..."}`
- 限制：最多 32 个 WebSocket 客户端，控制帧 ≤ 4 KiB，空闲 120 秒超时

## 存储格式

每天一个文件：`/var/cache/nasmon/YYYYMMDD.nm`（UTC 日期）。当前 `version = 3`；**格式版本变更视为破坏性**，版本不符的旧文件是可直接丢弃的监控数据，下次写入时截断重写。

```
文件头（16 字节）
  u32 magic "NMON" | u32 version | u64 reserved

记录（每条 16 字节对齐）
  u32 magic "NREC" | u32 length | u16 type | u8 source | u8 reserved | u64 ts
  | [entity: 32 字节定长名字（仅实体类记录）] | data | padding
```

`source` 为 `procfs/hwmon/smart/zpool`。`length` 为整条记录长度（含头、数据、填充），未知类型按长度跳过，因此新增记录类型（如未来的 `smart_written`）不需要动读取端。历史查询优先读内存 ring，超出部分才按天打开文件异步读取；降采样按 series 独立进行，`temp`/`smart_temp` 双源在此处按 hwmon > smart 去重。

## 部署为 systemd 服务

```ini
[Unit]
Description=Lightweight NAS monitor (C++/cobalt, netdata replacement)
After=network.target zfs.target

[Service]
Type=simple
ExecStart=/opt/nasmon/bin/nasmon --port 8787 --web-dir /opt/nasmon/www --data-dir /var/cache/nasmon --interval 5 --keep-days 30
Restart=on-failure
RestartSec=3

[Install]
WantedBy=multi-user.target
```

```bash
sudo install -Dm755 build/nasmon /opt/nasmon/bin/nasmon
sudo cp -r www /opt/nasmon/
sudo cp nasmon.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now nasmon
```

> 服务以 root 运行：`zpool` / `smartctl` 需要块设备权限；程序不经过 shell，且只写 `/var/cache/nasmon`。

## 前端说明

- 四张实时曲线（CPU / 内存 / 网络 / 磁盘 IO）+ ZFS 池表 + **容器/虚拟机状态表**（名称/类型/状态/Leader/启动时长，运行中之外的 state 高亮）+ **硬盘健康表（SMART）** + NFS 服务健康与客户端会话 + 温度历史 + 温度列表 + 进程 Top-N
- 曲线由 `/api/meta` 的 series 清单驱动：温度历史每个传感器一条线，点击下方色块可显示/隐藏；点击传感器标签只画线不填充面积
- 网络/磁盘曲线 = 所有实体 series 的差值按时间戳分桶求和再除以 Δts（后端存差值，前端算速率）
- 时间范围（10 分 / 1 时 / 6 时 / 24 时）保存在 `localStorage` 的 `nasmon.range`，刷新页面自动恢复
- 页面只使用 WebSocket 接收实时数据，断线后自动重连并用 `/api/meta` + `/api/history` 补齐历史，不再轮询

## 设计取舍

- 采集协程中 procfs 读取是同步的：数据量小、发生在内存文件系统，可接受
- **每实体一条记录、按关注信息拆类型**：smart 一次调用同时产出 `smart_temp` 与 `smart_health` 两条记录，盘温与健康度互不打包；日后新增关注信息（写入量等）= 新增一个记录类型 + 一个 struct，文件格式不动
- **差值在采集器内计算**：原始累计计数器只存在于采集器内存，重启后第一拍建基线、第二拍出数——没有落盘的原始计数器，也就没有读取端的差分逻辑
- **双源各存、查询去重**：hwmon 与 smartctl 看到的同一块盘温都落盘，去重只发生在查询/展示层，数据无损
- `smartctl` 每盘 0.1–1 秒，按 `--smart-every` 独立周期执行；打开失败/非 SMART 设备（退出位 2/16/32）不发记录，USB 桥自动重试 `-d sat`
- 所有协程由 `gather` 统一持有，取消时先关闭连接再释放共享对象，避免 detached 协程的 use-after-free
- HTTP 连接在移交 WebSocket 前必须 `expires_never()`，否则 keep-alive 超时会把升级后的连接一起关掉
