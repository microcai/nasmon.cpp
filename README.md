# nasmon

一个用于 NAS 的轻量系统监控服务，作为 netdata 的极简替代品。

单进程、单线程、全协程：从 procfs/sysfs 采集指标，必要时 `fork+exec` 调用 `zpool` / `smartctl`（不经过 shell），把采样写入按天切分的自有二进制文件，并通过 Boost.Beast 提供零外部依赖的 Web 仪表盘、JSON API 和 WebSocket 增量推送。

## 特性

- **单线程单事件循环**：C++23 协程（Boost.Cobalt）+ Asio io_uring，没有工作线程
- **增量推送**：样本只序列化一次，经 `feed` 非阻塞分发给所有 WebSocket 订阅者；慢客户端只会丢自己的样本，不会拖慢采集
- **独立采样周期**：CPU/内存/网络/磁盘、进程 Top-N、温度、ZFS、NFS 各自按节奏采集，慢源（smartctl/zpool）不阻塞快源
- **NFS 服务监控**：读取内核 nfsd 统计（线程/请求/读写操作/回复缓存/陈旧句柄/RPC 错误/线程池排队压力）并列出 NFSv4 客户端会话，纯 procfs，无需 fork
- **按天存储**：`/var/cache/nasmon/YYYYMMDD.nm`，可丢弃、可裁剪，内存 ring 保留近期数据供查询
- **温度按盘位展示**：结合 udev `/dev/disk/by-bay`，`sdX` 会显示成 `exp-0-disk-N` 硬盘笼盘位
- **零前端依赖**：`www/` 里是纯 HTML/CSS/JS + Canvas，无外部 CDN

## 架构

```mermaid
flowchart LR
    subgraph collectors["采集协程（各自独立周期）"]
        A1["collect_fast<br/>CPU / 内存 / 网络 / 磁盘"]
        A2["collect_proc<br/>进程 Top-N"]
        A3["collect_temp<br/>hwmon + smartctl"]
        A4["collect_zfs<br/>zpool list"]
        A5["collect_nfs<br/>nfsd 统计 + 客户端"]
    end

    FS["procfs / sysfs"]
    EXT["zpool / smartctl<br/>fork+exec + 异步管道"]

    FS --> A1
    FS --> A2
    FS --> A3
    FS --> A5
    EXT --> A3
    EXT --> A4

    A1 --> FD["feed<br/>一次序列化，多订阅者"]
    A2 --> FD
    A3 --> FD
    A4 --> FD
    A5 --> FD

    A1 --> ST["store<br/>内存 ring + 写队列"]
    A2 --> ST
    A3 --> ST
    A4 --> ST
    A5 --> ST

    FD --> WS["ws 会话<br/>增量推送 + 控制帧"]
    ST --> HTTP["HTTP API<br/>/api/meta /current /history"]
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
    W-->>B: hello {version, meta}
    loop 每个采样周期
        S->>F: publish(batch)（不挂起）
        F->>W: on_sample(共享只读帧)
        W->>B: 推送 JSON 帧（只保留最新样本）
        S->>ST: submit(batch)（同步入队）
        ST->>D: 写协程批量追加（io_uring）
    end
    B->>W: {"type":"cmd","action":"ping","id":1}
    W-->>B: {"type":"ack","id":1,"result":{...}}
    Note over B: 断线重连后<br/>用 /api/history 补齐历史
```

### 进程生命周期

```mermaid
stateDiagram-v2
    [*] --> 初始化 : co_main 解析参数
    初始化 --> 运行中 : gather(采集 ×4, 写协程, HTTP)
    运行中 --> 停机 : SIGTERM / SIGINT
    停机 --> [*] : 取消传播，关闭全部连接，释放 store/feed
```

## 目录结构

```
src/
  main.cpp     参数解析、采样任务编排、gather 生命周期管理
  sample.hpp/.cpp  数据模型 + v2 二进制编解码 + JSON 输出
  collect.hpp/.cpp procfs/sysfs 采集，zpool/smartctl 异步 fork+exec
  store.hpp/.cpp   内存 ring、按天文件写入/读取、历史降采样
  feed.hpp/.cpp    WebSocket 扇出（一次序列化，多订阅者）
  http.hpp/.cpp    Beast HTTP 服务器、静态文件、JSON API、WS 升级
  ws.hpp/.cpp      WebSocket 会话：推送协程与命令读取协程竞速
www/            仪表盘（index.html / app.js / style.css）
nasmon.service   systemd 单元示例
```

## 构建

依赖：

- C++23 编译器（`std::format`，建议 GCC 13+）
- CMake ≥ 3.20、Ninja
- `liburing`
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
| `--temp-every` | `30` | 温度记录周期（秒） |
| `--zfs-every` | `30` | `zpool list` 周期（秒） |
| `--nfs-every` | `15` | nfsd 统计与 NFSv4 客户端列表周期（秒） |
| `--smart-every` | `60` | smartctl 温度缓存 TTL（秒） |
| `--keep-days` | `30` | 数据文件保留天数，`0` 表示不清理 |
| `--top-n` | `8` | 进程 Top-N 数量 |

## HTTP / WebSocket 接口

| 方法 | 路径 | 说明 |
| --- | --- | --- |
| GET | `/api/meta` | 主机名、服务版本、采样周期、当前时间 |
| GET | `/api/current` | 每种类型的最新记录（JSON 数组） |
| GET | `/api/history?seconds=N&points=M` | 历史数据，按类型降采样到最多 M 点 |
| GET | `/ws` | WebSocket：样本推送 + 控制命令 |
| GET | `/<path>` | `web_dir` 下的静态文件（拒绝 `..`） |

样本 JSON 统一为 `{"type":"cpu","ts":1700000000,"data":{...}}`，`type` 取 `cpu/ram/net/disk/temp/zfs/proc/nfs`。

WebSocket 协议：

- 建连后服务端先发一帧 `{"type":"hello","version":2,"meta":{...}}`
- 之后每个采样周期推送一帧 JSON 数组；客户端处理不过来时只会丢失中间样本（仅保留最新帧）
- 客户端命令帧：`{"type":"cmd","id":1,"action":"ping"}`，返回 `{"type":"ack","id":1,"ok":true,"result":{"now":...,"interval":5}}`
- 错误返回 `{"type":"error","id":...,"code":"...","message":"..."}`
- 限制：最多 32 个 WebSocket 客户端，控制帧 ≤ 4 KiB，空闲 120 秒超时

## 存储格式

每天一个文件：`/var/cache/nasmon/YYYYMMDD.nm`（UTC 日期）。

```
文件头（16 字节）
  u32 magic "NMON" | u32 version | u64 reserved

记录（每条 16 字节对齐）
  u32 magic "NREC" | u32 length | u16 type | u16 reserved | u64 ts | data | padding
```

`length` 为整条记录长度（含头、数据、填充），未知类型按长度跳过，因此格式可向前扩展。历史查询优先读内存 ring，超出部分才按天打开文件异步读取。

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

- 四张实时曲线（CPU / 内存 / 网络 / 磁盘 IO）+ ZFS 池表 + NFS 服务健康与客户端会话 + 温度历史 + 温度列表 + 进程 Top-N
- 温度历史按传感器分多条折线，点击下方色块可显示/隐藏；点击传感器标签只画线不填充面积
- 时间范围（10 分 / 1 时 / 6 时 / 24 时）保存在 `localStorage` 的 `nasmon.range`，刷新页面自动恢复
- 页面只使用 WebSocket 接收实时数据，断线后自动重连并用 `/api/history` 补齐历史，不再轮询

## 设计取舍

- 采集协程中 procfs 读取是同步的：数据量小、发生在内存文件系统，可接受
- `smartctl` 每盘 0.1–1 秒，结果按 `--smart-every` 缓存，避免频繁扫盘
- 所有协程由 `gather` 统一持有，取消时先关闭连接再释放共享对象，避免 detached 协程的 use-after-free
- HTTP 连接在移交 WebSocket 前必须 `expires_never()`，否则 keep-alive 超时会把升级后的连接一起关掉
