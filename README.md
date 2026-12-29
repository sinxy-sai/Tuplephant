# miniDB

miniDB 是一个用 C 编写的单机数据库项目，参考 PostgreSQL 的关系模型、查询执行和事务设计。早期版本从 [cstack/db_tutorial](https://github.com/cstack/db_tutorial) 起步。

## 快速开始

在 Linux 或 WSL 2 的 Ubuntu 终端中运行以下命令。

```sh
sudo apt-get install build-essential
git clone https://github.com/sinxy-sai/mini-database.git
cd mini-database
make db
./db --sql bank.db
```

用分号结束一条 SQL，可以分多行输入。以下示例在一个新文件中执行一次。

```sql
CREATE TABLE accounts (
    id INT PRIMARY KEY,
    name VARCHAR(32) UNIQUE NOT NULL,
    balance BIGINT NOT NULL
);
INSERT INTO accounts VALUES (1, 'Alice', 1000), (2, 'Bob', 500);

BEGIN;
UPDATE accounts SET balance = balance - 100 WHERE id = 1;
UPDATE accounts SET balance = balance + 100 WHERE id = 2;
COMMIT;

SELECT name, balance FROM accounts WHERE balance >= 600;
```

结果中 Alice 的余额为 900，Bob 为 600。用 `.exit` 退出后重新打开同一文件，运行 `SHOW TABLES;` 和 `SELECT * FROM accounts;` 可检查持久化结果。脚本可以用 `./db --sql bank.db < script.sql` 执行。任一语句出错时客户端会打印错误、继续读取并以非零状态退出。

## 功能和边界

- 表支持 `CREATE TABLE`、`DROP TABLE` 和 `SHOW TABLES`。类型包括 64 位有符号整数（`INT`、`INTEGER`、`BIGINT`）、`BOOLEAN`、`TEXT` 和以字节计长的 `VARCHAR(n)`。
- 支持单列和复合主键、单列 `UNIQUE`、`NOT NULL` 和指向已有表唯一列的 `REFERENCES`。修改完成后立即检查外键，拒绝破坏引用的更新和删除。
- 支持批量 `INSERT`、`UPDATE`、`DELETE`、投影、`WHERE`、`LIMIT`、算术和布尔表达式、`IS [NOT] NULL`。标识符按 ASCII 小写匹配，字符串内的单引号写成两个单引号。
- 默认每条语句自动提交。显式事务内出错后须回滚，失败事务的 `COMMIT` 会回滚。客户端断开丢弃未提交修改。并发会话读各自的快照，同一版本上只有第一个写事务能提交，冲突后需重试整笔事务。
- [存储格式与恢复](docs/storage.md) 采用 4 KiB 堆页和只追加的事务日志。目前面向小型实验数据，每个库最多 96 张表，每张表最多 24 列，一行必须能放进一页。SQL 语法和文件格式均为 miniDB 自定义。请勿用于生产数据。

## 查询与索引

```sh
./db --sql stars.db < examples/stars.sql
```

[收藏示例](examples/stars.sql) 通过三张表保存用户、仓库和 Star。以下查询会保留没有收藏的用户，依次返回 Alice 2、Bob 1、Cam 0。

```sql
SELECT u.name, COUNT(s.repo_id) AS favorites
FROM users u LEFT JOIN stars s ON s.user_id = u.id
GROUP BY u.name ORDER BY favorites DESC, u.name;
```

- 查询支持 `INNER JOIN`、`LEFT JOIN`、`DISTINCT`、`GROUP BY`、`COUNT`、`SUM`、`MIN`、`MAX`、多列排序、`LIMIT` 与 `OFFSET`。最多连接 8 个表，排序和分组各最多 8 个键。聚合函数可作为输出列，排序可引用输出别名。
- 单列唯一键和主键在写入时自动建立索引。其他列可用 `CREATE INDEX stars_by_user ON stars(user_id);` 建立单列索引，用 `DROP INDEX stars_by_user;` 删除。
- `EXPLAIN SELECT * FROM stars WHERE user_id = 1;` 显示执行计划。优化器按规则为简单等值或范围谓词选择索引，连接按书写顺序执行。排序、分组和查询结果在内存完成，每条语句的临时分配区上限为 128 MiB。

## 使用 PostgreSQL 客户端本地连接

服务端支持 PostgreSQL v3 的 Simple Query 消息及文本结果。先在一个终端启动服务，数据库文件路径由服务端指定。

```sh
mkdir -m 700 "$HOME/.minidb-run"
./db --serve bank.db "$HOME/.minidb-run"
```

在另一个终端使用支持简单查询的客户端。例如安装 PostgreSQL 客户端后执行以下命令。

```sh
psql -X -h "$HOME/.minidb-run" -p 5432 -d mini -c 'SELECT * FROM accounts;'
```

这个端口号只用于命名 Unix 套接字，不会打开 TCP 端口。每个连接使用独立进程，退出客户端后用 Ctrl+C 停止监听。每条消息最多 1 MiB。同一条查询消息中多条语句默认进入一个隐式事务，出错时中止该批次。并发写冲突返回 SQLSTATE `40001`。

访问权限依赖私有目录，客户端声明的用户名和数据库名不参与鉴权或选库。当前只适合本机同一操作系统用户测试。尚未实现 PostgreSQL 系统目录、扩展查询协议、预处理语句、TLS 或密码认证。客户端依赖系统目录的元命令可能无法使用。

## 备份和恢复

```sh
./db --backup bank.db bank-snapshot.db
./db --backup bank-snapshot.db restored.db
./db --sql restored.db
```

这两个复制步骤都要求目标路径尚不存在。备份以只读方式打开 SQL 库，选取复制开始时最新的完整提交，可以在本地服务运行期间执行。备份文件包含表目录、数据和索引，可单独打开。复制时跳过历史页版本，适合压缩反复更新产生的日志。恢复后先核对数据，停掉旧连接再切换文件。备份目标目录需要支持硬链接。

## 旧文件迁移

`./db old.db` 可以继续使用已有的单表 B+ 树文件和原命令。新建 SQL 数据库推荐显式使用 `--sql`。需要迁移时，请选择新的目标文件，先备份原文件，再运行以下命令。

```sh
./db --export-legacy old.db > users.sql &&
./db --sql migrated.db < users.sql
```

导出只读，表名为 `users`。如果旧库含重复 ID，主键检查会使本次导入整体回滚，原记录可在导出文件中核对。

## 开发和测试

```sh
sudo apt-get install ruby-full ruby-dev ruby-bundler python3
bundle config set --local path vendor/bundle
bundle install
make test        # RSpec 存储、SQL、事务、备份和本地协议测试
make check       # 增加 400 条与 SQLite 的结果对照
make sanitize    # 用 ASan 和 UBSan 重新编译并运行全部检查
```

`make run` 使用当前目录下的 `mydb.db`，`make clean` 只清理编译产物。
测试在独立的临时目录中运行。服务端测试需要允许本地 Unix 套接字。对照测试使用 Python 标准库的 sqlite3，数据库程序本身只依赖 C 和 Linux 系统接口。

## 发布 Release

本项目使用语义化版本号，并通过预发布后缀区分非生产版本：

- `v0.1.0-alpha.1`：早期实验版本，功能可能变化
- `v0.1.0-beta.1`：功能基本稳定，但仍不建议用于生产环境
- `v0.1.0`：稳定版本

发布流程由 GitHub Actions 自动完成。推送符合 `v*` 格式的标签后，Actions 会先安装依赖并运行 `make test`；测试通过后读取 Release 模板、生成 changelog、组合完整的 Release 正文，最后创建 GitHub Release 并上传源代码压缩包。带有 `-alpha` 或 `-beta` 后缀的版本会自动标记为预发布版本。

例如，发布一个非生产版本：

```bash
git tag -a v0.1.0-alpha.1 -m "release: v0.1.0-alpha.1"
git push origin v0.1.0-alpha.1
```

Release 描述模板见 [`RELEASE_TEMPLATE.md`](.github/RELEASE_TEMPLATE.md)。工作流会自动替换版本号、版本状态、提交范围和 changelog，不需要手动编辑 Release 正文。
