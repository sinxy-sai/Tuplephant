# Tuplephant 使用指南

以下示例从[快速开始](../README.md#运行第一个示例)生成的 `stars.db` 继续。请在仓库根目录运行命令。

## 交互式 SQL 与脚本

```sh
./tuplephant --sql stars.db
```

命令行支持跨行 SQL。用分号结束语句，单独输入 `.exit` 或 `\q` 退出。退出时，尚未提交的修改将被丢弃。

也可以通过标准输入运行脚本，例如 `./tuplephant --sql app.db < script.sql`。默认每条语句单独提交。客户端遇到错误会报告原因并继续读取，最终以非零状态退出。需要整批成功或回滚时，用 `BEGIN;` 和 `COMMIT;` 包住整批操作。事务内发生错误后执行 `ROLLBACK;`，此时即使执行 `COMMIT;` 也会回滚。

## 用 psql 连接

在第一个终端创建私有目录并启动服务。目录必须属于当前操作系统用户。

```sh
mkdir -p -m 700 "$HOME/.tuplephant"
./tuplephant --serve stars.db "$HOME/.tuplephant"
```

在第二个终端执行以下查询。Ubuntu 用户可以通过 `sudo apt-get install postgresql-client` 安装 psql。

```sh
psql -X -h "$HOME/.tuplephant" -p 5432 -d tuplephant -c 'SELECT * FROM repos ORDER BY id;'
```

服务端启动时选择数据库文件。连接参数中的数据库名和用户名不参与选库或鉴权。`5432` 用于命名 Unix 套接字，服务不会监听 TCP 端口。使用完毕后先退出客户端，再在第一个终端按 Ctrl+C 停止监听。

每个客户端连接由独立进程处理。并发事务可以读取各自的快照。如果另一个写事务先提交，当前写事务会收到 SQLSTATE `40001`。执行 `ROLLBACK;` 后，重新读取数据并重试整笔事务。

服务端支持 PostgreSQL v3 的 Simple Query 消息和文本结果，消息上限为 1 MiB。同一条消息中的多条 SQL 默认在一个隐式事务内执行，遇错会中止该批次。当前没有实现扩展查询协议、预处理语句、系统目录、密码认证或 TLS。请仅在同一操作系统用户的私有目录中使用。

## 在线备份与恢复

```sh
./tuplephant --backup stars.db stars-snapshot.db
./tuplephant --backup stars-snapshot.db restored.db
./tuplephant --sql restored.db
```

备份只读打开源库，复制开始时最新的完整提交。每个目标路径都必须尚不存在，所在目录需要支持硬链接。备份文件可以独立打开，再复制一份用于恢复能让原备份保持不变。

若用的是未改动的收藏示例，以下查询应返回 3。

```sql
SELECT COUNT(*) FROM stars;
```

切换到恢复文件前，先关闭旧连接并停止服务。请勿在进程仍打开数据库时替换其文件。更多细节见[存储与恢复](storage.md)。

## 迁移旧版单表文件

更名没有改变现有 SQL 数据库的格式，原来的 SQL 文件可以直接打开。只有使用旧版单表 B+ 树文件并希望改用 SQL 时，才需要导出。可以先用 `./tuplephant old.db` 和旧命令查看数据。

请先备份旧文件，并为导出脚本和目标库选择新路径。

```sh
./tuplephant --export-legacy old.db > users.sql &&
./tuplephant --sql migrated.db < users.sql
```

导出过程只读。脚本在一个事务内创建 `users(id, username, email)` 并导入全部记录。旧库中的重复 ID 会触发主键检查，整个导入事务随之回滚，原记录仍可在导出文件中核对。
