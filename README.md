<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/brand/Tuplephant-Seated-Dark.svg">
    <img src="assets/brand/Tuplephant-Seated-Light.svg" width="148" height="148" alt="Tuplephant">
  </picture>
</p>

<h1 align="center">Tuplephant</h1>

<p align="center">用 C 从零实现的单机关系型数据库</p>

<p align="center">
  <a href="examples/stars.sql">SQL 示例</a> ·
  <a href="docs/operations.md">连接与备份</a> ·
  <a href="docs/storage.md">存储与恢复</a> ·
  <a href="CHANGELOG.md">版本记录</a> ·
  <a href="LICENSE">MIT 许可</a>
</p>

Tuplephant 把表、索引和事务日志保存在一个文件里。你可以直接在终端运行 SQL，也可以启动本地服务，让多个 PostgreSQL 客户端连接同一份数据。

项目参考 PostgreSQL 的查询执行和事务设计，适合用小规模数据研究数据库内核。SQL 语法和客户端协议只支持部分功能，文件格式由 Tuplephant 定义。请勿用于生产数据。

## 运行第一个示例

在 Linux 或 WSL 2 上准备好 GCC 和 GNU Make。Ubuntu 用户可以用 `sudo apt-get install build-essential` 安装编译工具。在仓库根目录执行以下命令，首次运行请使用新的数据库文件。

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

## 支持的功能

| 模块 | 能力 |
| --- | --- |
| 表与约束 | 建表、删表、`SHOW TABLES`、主键、复合主键、唯一约束、非空约束、单列外键 |
| 数据类型 | 64 位有符号整数、布尔值、`TEXT`、按字节限长的 `VARCHAR(n)` 和 `NULL` |
| 读写 | 批量插入、更新、删除、条件过滤、算术和布尔表达式 |
| 查询 | 内连接、左连接、去重、分组、`COUNT`、`SUM`、`MIN`、`MAX`、多列排序和分页 |
| 索引 | 单列有序索引、等值和范围查找、索引连接、`EXPLAIN` |
| 事务 | 自动提交、显式事务、快照读取、写冲突检测、崩溃恢复和在线备份 |

每个数据库最多容纳 96 张表，每张表最多 24 列，单条记录必须放进一个 4 KiB 页。写事务在整个数据库范围内检测冲突，即使修改不同的表也可能需要重试。索引会在表修改后重建，排序和分组在内存中完成。具体限制见[存储设计](docs/storage.md)。

## 常用命令

| 任务 | 命令 |
| --- | --- |
| 打开或新建 SQL 数据库 | `./tuplephant --sql app.db` |
| 启动本地服务 | `./tuplephant --serve app.db "$HOME/.tuplephant"` |
| 备份到新文件 | `./tuplephant --backup app.db snapshot.db` |
| 导出旧版单表数据库 | `./tuplephant --export-legacy old.db > users.sql` |
| 查看帮助 | `./tuplephant --help` |

本地服务使用私有 Unix 套接字，启动前须创建权限为 `0700` 的目录。详见[使用 psql、恢复备份和迁移旧文件](docs/operations.md)。已有脚本可以继续使用 `make db` 和 `./db`。

## 阅读源码

从一条 `SELECT` 开始，可以沿着下面的路径跟踪数据。

1. [命令行](db.c) 或 [PostgreSQL 协议服务](src/server.c) 接收 SQL。
2. [语句执行器](src/sql.c) 管理事务和语句分派，[解析器](src/parser.c) 解析表达式并绑定列名。
3. [查询执行器](src/query.c) 选择扫描方式，执行连接、分组和排序。
4. [索引](src/index.c) 定位记录，[堆表](src/heap.c) 解码变长行，[存储层](src/store.c) 读取事务快照中的页。

## 开发与测试

编译数据库只需要 C 工具链。测试使用 Ruby、RSpec 和 Python 3，在 Ubuntu 上可以这样运行。

```sh
sudo apt-get install ruby-full ruby-dev ruby-bundler python3
bundle config set --local path vendor/bundle
bundle install
make check
make sanitize
```

`make test` 运行 RSpec 用例。`make check` 还会用 SQLite 对照 400 条查询的结果。`make sanitize` 在 AddressSanitizer 和 UndefinedBehaviorSanitizer 下重跑全部检查。协议测试需要本地 Unix 套接字权限。

## 项目来源

早期单表原型参考了 [cstack/db_tutorial](https://github.com/cstack/db_tutorial)。项目采用 [MIT 许可证](LICENSE)。
