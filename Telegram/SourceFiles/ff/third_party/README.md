# 内嵌的 SQLite（合并版）

## 来源

- 版本：**3.46.1**（2024-08-13）
- 下载地址：`https://www.sqlite.org/2024/sqlite-amalgamation-3460100.zip`
- 文件：`sqlite3.c`、`sqlite3.h`、`sqlite3ext.h`（`shell.c` 未纳入，不需要命令行工具）

## 为什么内嵌，而不是走 `Libraries`

tdesktop 的构建里**完全没有** sqlite：全仓 `CMakeLists.txt` / `cmake/` / `prepare/*.py`
搜不到任何 `sqlite` 字样，`Libraries` 里也没有。要按 `Libraries` 的路子加，就得同时改
`Telegram/build/prepare/{win,linux,mac}.sh`、Dockerfile 和 CI，代价远大于收益。

合并版（amalgamation）是 SQLite 官方推荐的内嵌方式：一个 `.c` + 一个 `.h`，无外部依赖，
三个平台用同一份源码，**不需要动 `Libraries` 和任何 prepare 脚本**。

## 编译约定

- 作为 C 源文件加进 `Telegram` 目标（`Telegram/CMakeLists.txt` 里 `ff/third_party/sqlite3.c`）。
- **不能**吃到工程的预编译头：`target_precompile_headers` 只对 `CXX,OBJCXX` 生效，
  而这是 `.c`，所以不会被塞 `stdafx.h`。若将来把它改成 `.cpp`，必须先把 PCH 关掉。
- 编译定义见 `CMakeLists.txt` 里的 `set_source_files_properties`：
  `SQLITE_THREADSAFE=1`（serialized，多线程共用一个连接也安全）、
  `SQLITE_OMIT_LOAD_EXTENSION=1`（不要动态加载扩展）。
- 这个目录里的文件**不要跑 clang-format**：会改动十万行，且下次换版本时整文件冲突。

## 升级

换版本时只替换这三个文件 + 改本文件里的版本号和 URL，不要改动 `sqlite3.c` 内容。
