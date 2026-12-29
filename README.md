# miniDB

miniDB 是一个用 C 编写的单机数据库项目，参考 PostgreSQL 的关系模型、查询执行和事务设计。早期版本从 [cstack/db_tutorial](https://github.com/cstack/db_tutorial) 起步。

## 快速开始

在 Linux 或 WSL 2 的 Ubuntu 终端中运行以下命令。

```sh
sudo apt-get install build-essential
git clone https://github.com/sinxy-sai/mini-database.git
cd mini-database
make db
./db mydb.db
```

输入以下命令后，再次打开同一文件可以读到写入的行。

```text
insert 1 alice alice@example.com
select
.btree
.exit
```

## 存储

当前文件包含一棵按无符号整数 ID 排序的 B+ 树，每页 4 KiB。叶页保存固定的 ID、用户名和邮箱，游标沿叶页链顺序扫描。页缓存随访问增长。一个文件同时只允许一个进程打开，正常退出时写回，异常中止可能丢失数据。请使用测试数据。

## 开发和测试

```sh
sudo apt-get install ruby-full ruby-dev ruby-bundler
bundle config set --local path vendor/bundle
bundle install
make test
```

`make run` 使用当前目录下的 `mydb.db`，`make clean` 只清理编译产物。
测试在独立的临时目录中运行。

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
