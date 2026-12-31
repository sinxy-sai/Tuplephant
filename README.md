<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/brand/Tuplephant-Seated-Dark.svg">
    <img src="assets/brand/Tuplephant-Seated-Light.svg" width="148" height="148" alt="Tuplephant">
  </picture>
</p>

<h1 align="center">Tuplephant</h1>

<p align="center">用 C 从零实现的单机关系型数据库 · v1.1 开发版</p>

<p align="center">
  <a href="examples/stars.sql">SQL 示例</a> ·
  <a href="docs/operations.md">升级与运维</a> ·
  <a href="docs/storage.md">存储与恢复</a> ·
  <a href="CHANGELOG.md">版本记录</a> ·
  <a href="LICENSE">MIT 许可</a>
</p>

Tuplephant 把表、索引和事务日志保存在一个文件里。你可以直接在终端运行 SQL，也可以启动本地服务，让多个 PostgreSQL 客户端连接同一份数据。

项目参考 PostgreSQL 的查询执行和事务设计，适合用小规模数据研究数据库内核。SQL 语法和客户端协议只支持部分功能，文件格式由 Tuplephant 定义。请勿用于生产数据。

**从旧版本升级**　请先备份并在副本上执行 `./tuplephant --check 副本路径`。当前版本可读 v0.2 至 v1.0 的 SQL 文件，第一次写入、备份或检查点会写出新版格式。旧程序无法读取这些新帧。[升级说明](docs/operations.md#从旧版-sql-文件升级)列出了可回退的操作顺序。

## 运行第一个示例

在 Linux 或 WSL 2 上准备好 GCC、GNU Make 和 OpenSSL 开发库。Ubuntu 用户可以用 `sudo apt-get install build-essential libssl-dev openssl` 安装编译工具。在仓库根目录执行以下命令，首次运行请使用新的数据库文件。

```sh
make
./tuplephant --sql stars.db < examples/stars.sql
```

[示例脚本](examples/stars.sql) 创建用户、仓库和收藏记录三张表。第一条查询统计每位用户收藏的仓库数。

```sql
SELECT u.name, COUNT(s.repo_id) AS favorites
FROM users u LEFT JOIN stars s ON s.user_id = u.id
GROUP BY u.name ORDER BY favorites DESC, u.name;
```

```text
name | favorites
Alice | 2
Bob | 1
Cam | 0
```

Cam 还没有收藏仓库。`LEFT JOIN` 保留了这一行，`COUNT(s.repo_id)` 跳过空值，所以结果是 0。

## 看一次回滚如何改变查询计划

执行 `./tuplephant --sql stars.db` 打开刚才的文件。在 `tuplephant>` 提示符下输入以下 SQL，每条语句以分号结尾。

```sql
BEGIN;
DROP INDEX stars_by_user;
EXPLAIN SELECT repo_id FROM stars WHERE user_id = 1;
ROLLBACK;
EXPLAIN SELECT repo_id FROM stars WHERE user_id = 1;
```

第一次会看到 `Seq Scan on stars`。回滚撤销了索引删除操作，同一条查询就会显示 `Index Scan on stars.user_id using stars_by_user`。输入 `.exit` 退出。

## 用保存点试改数据

下面的操作沿用示例库。它临时增加一列，试着给仓库打分，查看修改结果，然后回到保存点，最后撤销整个实验。

```sql
BEGIN;
ALTER TABLE repos ADD COLUMN score REAL NOT NULL DEFAULT 0;
SAVEPOINT initial_scores;
UPDATE repos SET score = 4.5 WHERE name LIKE 'Tuple%' RETURNING id, name, score;
SELECT AVG(score) FROM repos WHERE id IN (SELECT repo_id FROM stars);
ROLLBACK TO initial_scores;
SELECT name, score FROM repos ORDER BY id;
ROLLBACK;
```

## 支持的功能

| 模块 | 能力 |
| --- | --- |
| 表与约束 | 建表、删表、增加列、默认值、主键、复合主键、唯一约束、非空约束、单列外键 |
| 类型 | 64 位整数、双精度浮点数、布尔值、`TEXT`、按字节限长的 `VARCHAR(n)` 和 `NULL` |
| 读写 | 批量插入、更新、删除、`RETURNING`、算术、三值逻辑、`LIKE`、`BETWEEN`、`IN` 列表及非关联子查询 |
| 查询 | 内连接、左连接、去重、分组、`COUNT`、`AVG`、`SUM`、`MIN`、`MAX`、多列排序和分页 |
| 执行计划 | 增量 B+ 树、复合唯一索引、嵌套循环、哈希连接、单表外部排序、`ANALYZE` 和 `EXPLAIN ANALYZE` |
| 事务 | 自动提交、MVCC 行版本链、读已提交、可重复读、串行化、行锁与死锁检测、写冲突检测、嵌套保存点、日志恢复和检查点 |
| 客户端 | 私有 Unix 套接字、强制 TLS 的本机 TCP、可选双向证书校验、SCRAM-SHA-256 与通道绑定、读写角色、PostgreSQL v3 简单查询与扩展查询、二进制绑定、分批取行、查询取消、COPY 批量传输 |
| 运维 | 表与索引目录、会话统计、只读完整性检查、在线备份和 CSV 导入导出 |

每个文件最多 96 张表，每张表最多 24 列，单条记录须放入一个 4 KiB 页。写事务可能因其他会话提交而需要重试。单条语句的临时内存上限为 128 MiB，事务脏页另计。分组、复杂排序和大批写入仍受内存限制。参见[存储与并发设计](docs/storage.md)。

## 常用命令

| 任务 | 命令 |
| --- | --- |
| 打开或新建 SQL 数据库 | `./tuplephant --sql app.db` |
| 启动本地服务 | `./tuplephant --serve app.db "$HOME/.tuplephant"` |
| 校验快照中的堆、索引和约束 | `./tuplephant --check app.db` |
| 压缩历史日志 | `./tuplephant --checkpoint app.db` |
| 导出 CSV | `./tuplephant --export-csv app.db users > users.csv` |
| 向已有表导入 CSV | `./tuplephant --import-csv app.db users < users.csv` |
| 备份到新文件 | `./tuplephant --backup app.db snapshot.db` |
| 导出旧版单表数据库 | `./tuplephant --export-legacy old.db > users.sql` |
| 查看帮助 | `./tuplephant --help` |

`--serve` 使用私有 Unix 套接字，启动前须创建权限为 `0700` 的目录。启用本机 TCP 前请阅读[角色密码、协议限制与备份恢复](docs/operations.md)。已有脚本可以继续使用 `make db` 和 `./db`。

## 阅读源码

从一条 `SELECT` 开始，可以沿着下面的路径跟踪数据。

1. [命令行](db.c) 或 [PostgreSQL 协议服务](src/server.c) 接收 SQL。
2. [语句执行器](src/sql.c) 管理事务和语句分派，[解析器](src/parser.c) 解析表达式并绑定列名。
3. [查询执行器](src/query.c) 选择扫描方式，执行连接、分组和排序。
4. [索引](src/index.c) 定位记录，[堆表](src/heap.c) 解码变长行，[存储层](src/store.c) 读取事务快照中的页。

## 开发与测试

编译需要 C 工具链和 OpenSSL 1.1.1 或更新的开发库。测试使用 Ruby、RSpec 和 Python 3，在 Ubuntu 上可以这样运行。

```sh
sudo apt-get install ruby-full ruby-dev ruby-bundler python3 libpq5 postgresql-client libssl-dev openssl
bundle config set --local path vendor/bundle
bundle install
make check
make sanitize
```

`make check` 运行 RSpec、400 条 SQLite 对照查询和一个包含 32,000 行的混合写入与恢复测试。系统装有 `libpq.so.5` 时还会用 libpq 13 或以上版本验证 TLS 通道绑定、角色权限、取消、预处理和 COPY。安装了 psql 时会额外运行客户端导出测试。单独运行 `make test-libpq` 可强制执行该检查。协议测试需要本地 Unix 套接字和回环网络。

`make sanitize` 在 AddressSanitizer 和 UndefinedBehaviorSanitizer 下重跑检查。`make bench` 测量每次重新打开文件后的读写耗时和文件增长量。5 万行主键表中更新一个非键整数的基线从 v0.2 的 422,316 字节降至 4,116 字节。该数字衡量单次提交追加的数据量，不能直接推算吞吐量。

## 项目来源

早期单表原型参考了 [cstack/db_tutorial](https://github.com/cstack/db_tutorial)。项目采用 [MIT 许可证](LICENSE)。
