# Tuplephant 使用指南

以下示例从[快速开始](../README.md#运行第一个示例)生成的 `stars.db` 继续。请在仓库根目录运行命令。

## 从旧版 SQL 文件升级

当前版本可直接打开早期 MDB1 和 MDB2 文件，读取旧的有序索引目录。第一次写入对应的表时，会在同一事务里建立 B+ 树。新提交、备份和检查点使用 MDB3 帧。旧版程序会拒绝读取新帧。请先停止旧服务，保留一份原文件，再在新路径上升级。以下命令要求 `before-v1.db` 和 `candidate.db` 尚不存在。

```sh
cp -n stars.db before-v1.db
./tuplephant --check before-v1.db &&
./tuplephant --backup before-v1.db candidate.db &&
./tuplephant --check candidate.db
```

核对表结构、行数和常用查询后再将服务指向 `candidate.db`。需要回退时使用保留的旧版程序和升级前的原文件。回退不会包含切换后的新写入。不要让两个版本同时写同一数据库。

## 交互式 SQL 与脚本

```sh
./tuplephant --sql stars.db
```

命令行支持跨行 SQL。用分号结束语句，单独输入 `.exit` 或 `\q` 退出。退出时，尚未提交的修改将被丢弃。

也可以通过标准输入运行脚本，例如 `./tuplephant --sql app.db < script.sql`。默认每条语句单独提交。客户端遇到错误会报告原因并继续读取，最终以非零状态退出。需要整批成功或回滚时，用 `BEGIN;` 和 `COMMIT;` 包住整批操作。事务内发生错误后执行 `ROLLBACK;`，此时即使执行 `COMMIT;` 也会回滚。

## 隔离级别和保存点

```sql
BEGIN ISOLATION LEVEL REPEATABLE READ;
SAVEPOINT before_edit;
UPDATE users SET name = 'Alicia' WHERE id = 1 RETURNING id, name;
ROLLBACK TO before_edit;
RELEASE SAVEPOINT before_edit;
COMMIT;
```

默认使用 `SERIALIZABLE`。普通语句失败后，可以回退到已有保存点再继续。若提交时报冲突，请先执行 `ROLLBACK`，再重新读取数据并重试整个事务。服务端的冲突错误使用 SQLSTATE `40001`。各隔离级别的写入规则见[快照与隔离](storage.md#快照与隔离)。

## 行锁与任务领取

```sql
SET lock_timeout = 2000;
BEGIN ISOLATION LEVEL READ COMMITTED;
SELECT id FROM users ORDER BY id LIMIT 1 FOR UPDATE SKIP LOCKED;
COMMIT;
```

单表 SELECT 支持四种锁强度。普通快照读取不会等待行锁。下表列出不同事务锁定同一行时的兼容关系。

| 已持有的锁 | 请求 KEY SHARE | 请求 SHARE | 请求 NO KEY UPDATE | 请求 UPDATE |
| --- | --- | --- | --- | --- |
| FOR KEY SHARE | 允许 | 允许 | 允许 | 等待 |
| FOR SHARE | 允许 | 允许 | 等待 | 等待 |
| FOR NO KEY UPDATE | 允许 | 等待 | 等待 | 等待 |
| FOR UPDATE | 等待 | 等待 | 等待 | 等待 |

DELETE 和对主键或唯一键列赋值的 UPDATE 会自动获取 FOR UPDATE。其他 UPDATE 获取 FOR NO KEY UPDATE。写入带外键的行时，会在被引用的父行上获取 FOR KEY SHARE，因此其他事务仍可更新父行的普通字段。提交时如果合并了并发修改，还会重新校验外键。

NOWAIT 遇到冲突立即返回 55P03，SKIP LOCKED 跳过已锁定行后再计算 LIMIT。会话级 lock_timeout 以毫秒计，0 表示无限等待。死锁错误码为 40P01，应用应回滚并重试。

提交、回滚或进程退出会释放锁。回到保存点时撤销其后获得的锁和锁升级。锁定查询对目标行排序后再加锁，使用内存排序，暂不支持联表、聚合和去重。在可重复读下，目标行已被其他事务改写或删除时，锁定查询及更新、删除语句会在返回结果前报告 40001。其他行被修改不会使目标行失效。串行化事务的锁定查询仍会在快照过期时保守地报告冲突。运行检查点前先结束持锁事务。

## 模式和执行计划

```sql
SHOW TABLES;
DESCRIBE stars;
SHOW INDEXES;
ANALYZE stars;
EXPLAIN ANALYZE SELECT repo_id FROM stars WHERE user_id = 1;
SHOW STATS;
```

批量修改后可以重新运行 `ANALYZE`。它会写入统计信息，需要写权限。`EXPLAIN ANALYZE` 会实际执行 SELECT，输出统计行数和扫描量。`SHOW STATS` 显示本连接快照的页数、已提交日志字节、脏页数、缓存命中和未命中次数及保存点占用。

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

每个连接由独立进程处理。`--serve` 只监听私有 Unix 套接字。5432 用于命名套接字，连接参数中的用户名和数据库名不参与鉴权或选库。任何能访问此目录的进程都拥有读写权限。用完后先退出客户端，再按 Ctrl+C 停止服务。

## 本机 TCP 与角色

从 1.1 开发版起，TCP 连接必须使用 TLS 1.2 或更高版本。支持 PostgreSQL SSLRequest 协商和带 postgresql ALPN 的直接 TLS 连接。没有配置证书和私钥时服务拒绝启动。只使用本机私有 Unix 套接字时无需证书。

下面在新的临时目录生成一天有效的本机测试证书。长期使用请将服务器证书链和密钥放在受控路径，并为客户端配置受信任的 CA。不要将私钥提交到仓库。

~~~bash
tls_dir=$(mktemp -d)
openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj '/CN=localhost' \
  -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1' \
  -keyout "$tls_dir/server.key" -out "$tls_dir/server.crt"
chmod 600 "$tls_dir/server.key"
export TUPLEPHANT_TLS_CERT="$tls_dir/server.crt"
export TUPLEPHANT_TLS_KEY="$tls_dir/server.key"
echo "$TUPLEPHANT_TLS_CERT"
~~~

私钥须为当前用户拥有、其他用户不可访问的 PEM 文件。服务器不会交互式询问私钥口令。设置 TUPLEPHANT_TLS_CA 指向客户端 CA 文件后，服务器还会要求客户端提交受该 CA 信任的有效证书。客户端可用 PGSSLCERT 和 PGSSLKEY 指定自己的证书和密钥。双向证书校验与角色口令同时生效。

`--listen` 只绑定 `127.0.0.1`。writer 可读写，reader 可读取、查看结构和查询计划。只启用设置了密码的角色，至少启用一个。密码至少 16 字节，两个角色必须使用不同密码。以下 Bash 示例仅启用 reader，并避免将口令直接写入命令历史。

```bash
(
  unset TUPLEPHANT_WRITER_PASSWORD
  read -rsp 'Reader password  ' TUPLEPHANT_READER_PASSWORD
  export TUPLEPHANT_READER_PASSWORD
  ./tuplephant --listen stars.db 55432
)
```

在另一终端将 PGSSLROOTCERT 设为上面输出的证书路径，然后连接。

```sh
PGSSLMODE=verify-full PGCHANNELBINDING=require PGSSLROOTCERT=/path/to/server.crt psql -X -h 127.0.0.1 -p 55432 -U reader -W -d tuplephant -c 'SELECT COUNT(*) FROM stars;'
```

启用 writer 时以相同方式设置 `TUPLEPHANT_WRITER_PASSWORD`。TCP 默认使用 `SCRAM-SHA-256`，同时提供带 TLS 通道绑定的 `SCRAM-SHA-256-PLUS`。监听进程启动时为每个角色生成随机盐，使用 OpenSSL 的 PBKDF2-HMAC-SHA256 和 16,384 次迭代生成验证信息。客户端和服务端交换证明，口令本身不会通过 SCRAM 传输。建议使用随机生成的 ASCII 专属口令。目前按原始字节处理口令，未实现 Unicode SASLprep 规范化。

上面的示例使用 libpq 13 或更新版本。`verify-full` 校验服务器证书和主机名，`PGCHANNELBINDING=require` 要求把认证绑定到当前服务器证书。旧客户端如需 PostgreSQL 传统口令消息，可以显式设置服务端 `TUPLEPHANT_AUTH=password` 并重启。此模式仍然强制 TLS，但服务器会在加密通道内收到完整口令，客户端不能要求通道绑定。服务不会在 SCRAM 失败后自动切换模式。

请仅在可信本机环境使用，不要转发端口。数据库文件本身的权限仍需由操作系统管理。

## PostgreSQL v3 扩展查询

单条消息上限为 1 MiB。同一条简单查询消息内的多条 SQL 默认在一个隐式事务中执行。扩展查询支持 Parse、Bind、Describe、Execute、Close、Flush 和 Sync。未显式开启事务时，多个 Execute 在 Sync 时一并提交。中途出错会回滚这组写入，并跳过后续消息直到收到 Sync。

- 每连接支持 32 个命名语句、32 个命名执行上下文（portal）及各一个未命名槽位。Bind 最多接收 64 个参数。独立 Describe 可查询语句参数与结果类型，或绑定后的结果格式。DDL 等无返回行命令的完整校验留到执行时。
- 支持文本和二进制参数，类型范围包括布尔、int2、int4、int8、float4、float8 及文本。整数和浮点结果分别按数据库的 64 位类型返回。参数可从列和表达式推断，也可使用类型 OID 或 `$1::bigint` 等标注。未确定的参数按文本处理。
- Execute 可分批读取结果。第一次有行数限制的执行将结果存入临时文件，后续请求从上次位置继续，写操作仅执行一次。跨 Sync 保留 portal 时需要显式事务。提交或回滚会关闭 portal，命名语句保留到 Close 或断开连接。
- 兼容范围以 `spec/libpq.py` 和 `spec/server_spec.rb` 中的实际客户端和消息测试为准。依赖完整 PostgreSQL 类型、系统目录、扩展插件或复制协议的客户端可能无法使用。

## 会话与取消

启动响应提供 BackendKeyData 和常用 ParameterStatus。支持查询 `version()`、`pg_backend_pid()`、`current_user`、`current_database()`，以及 `SHOW transaction_isolation`、`SHOW transaction_read_only` 和 `SHOW application_name`。使用 `BEGIN READ ONLY` 或 `START TRANSACTION ISOLATION LEVEL READ COMMITTED READ ONLY` 可限制当前事务。数据库名仅表示客户端请求的名称，服务绑定的文件在启动时选定。

每个监听进程最多同时管理 128 个连接。客户端可以通过独立连接发送 PostgreSQL v3 CancelRequest，取消扫描或正在等待行锁的语句。监听进程会同时核对后端进程号和随机取消密钥，只有自己的子进程能收到取消信号。为兼容经典 libpq，单独的取消报文也允许通过未加密的本机连接发送，不包含角色口令。取消是尽力而为，已完成的提交不会被撤销。收到 57014 后，显式事务需先回滚或回到保存点。

## 用 PostgreSQL 客户端批量传输

连接上面示例的私有套接字后，可在 psql 中将 users 表复制到一个新表。请选用尚不存在的本地文件名，导出会覆盖同名文件。

~~~sql
\copy users TO 'users-local.csv' WITH (FORMAT csv, HEADER true)
CREATE TABLE users_copy (id INT PRIMARY KEY, name TEXT NOT NULL);
\copy users_copy FROM 'users-local.csv' WITH (FORMAT csv, HEADER true)
SELECT * FROM users_copy ORDER BY id;
~~~

psql 负责打开客户端文件，向服务器发送 COPY 表名 TO STDOUT 或 COPY 表名 FROM STDIN。服务器按表定义的顺序处理所有列，不接受服务器文件路径、外部程序、列子集或子查询。reader 和只读事务只允许导出。

- 默认文本格式用制表符分列，用 `\N` 表示 NULL。反斜线、制表符和换行分别写作 `\\`、`\t` 和 `\n`。
- WITH (FORMAT csv, HEADER true) 启用 CSV 和首行列名检查。省略 HEADER 时直接传输数据行。引号和空值规则见下节。
- WITH (FORMAT binary) 使用 PostgreSQL 二进制流的标准头和结束标记，标志及扩展长度为零。整数、浮点数、布尔值分别采用 int8、float8、bool 编码，文本按原始字节传输，接收表应使用相同的列类型。

导入将分片写入临时文件，单次最多 128 MiB，每条协议消息仍有 1 MiB 上限。收到 CopyDone 后才逐行校验。客户端发送 CopyFail、字段损坏或违反约束都会撤销本次导入。可以在显式事务中用保存点恢复。导出按当前快照逐行发送。

## CSV 交换

```sh
./tuplephant --export-csv stars.db users > users.csv
./tuplephant --sql import.db <<'SQL'
CREATE TABLE users (id INT PRIMARY KEY, name TEXT NOT NULL);
SQL
./tuplephant --import-csv import.db users < users.csv
./tuplephant --check import.db
```

目标表须已存在。首行列名和列顺序必须与表定义一致。逗号分隔字段，未加引号的空字段表示 NULL，`""` 表示空字符串。文本中的双引号用两个双引号表示，支持引号内的换行和 CRLF。导入只追加，遇到无效数据或约束冲突会整批回滚。导出按堆顺序读取，不保证排序。重定向会覆盖已有 CSV，请选用新路径。

## 手动检查点

日志大小随提交次数增长。先备份，再在维护窗口执行以下操作，并让已连接的客户端重连。预留至少一份快照的空间。

```sh
./tuplephant --backup stars.db before-checkpoint.db &&
./tuplephant --check before-checkpoint.db &&
./tuplephant --checkpoint stars.db &&
./tuplephant --check stars.db
```

检查点会回收历史版本和末尾未使用的页。单条删除语句通常不会立刻缩小文件。若检查发现完整帧校验失败，请保留故障文件并从已验证的备份恢复。

## 在线备份与恢复

```sh
./tuplephant --backup stars.db stars-snapshot.db
./tuplephant --backup stars-snapshot.db restored.db
./tuplephant --check restored.db
./tuplephant --sql restored.db
```

备份只读打开源库，复制开始时最新的完整提交。每个目标路径都必须尚不存在，所在目录需要支持硬链接。备份文件可以独立打开，再复制一份用于恢复能让原备份保持不变。

若用的是未改动的收藏示例，以下查询应返回 3。

```sql
SELECT COUNT(*) FROM stars;
```

切换到恢复文件前，先关闭旧连接并停止服务。请勿在进程仍打开数据库时替换其文件。更多细节见[存储与恢复](storage.md)。

## 迁移旧版单表文件

只有使用旧版单表 B+ 树文件并希望改用 SQL 时，才需要导出。可以先用 `./tuplephant old.db` 和旧命令查看数据。

请先备份旧文件，并为导出脚本和目标库选择新路径。

```sh
./tuplephant --export-legacy old.db > users.sql &&
./tuplephant --sql migrated.db < users.sql
```

导出过程只读。脚本在一个事务内创建 `users(id, username, email)` 并导入全部记录。旧库中的重复 ID 会触发主键检查，整个导入事务随之回滚，原记录仍可在导出文件中核对。
