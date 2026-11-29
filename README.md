# MiniVectorDB 加赛模拟

本项目在 OceanBase 的 `2026-competition-round2` 分支上从零实现轻量向量数据库。官方起点为 `f4d4e26653af823a7601668802f80e374ad6643c`。程序单进程、单客户端运行，从标准输入读取 JSON 行，所有恢复文件保存在 `/data`。启动时输出一行 `{"type":"ready"}`。[官方协议](STDIO_PROTOCOL.md) · [加赛题面](https://oceanbase.yuque.com/org-wiki-obtech-vh7w9r/hc3pio/lg8enxlmwg69unt6)

## 构建和运行

在项目根目录执行以下命令。镜像使用固定摘要的 GCC 13.3.0 和 C++20，从提交的源码构建静态 Linux x86-64 程序。通用 JSON 解析使用随源码提供的 nlohmann/json 3.11.3，许可保存在 `vendor/LICENSE.MIT`。SQL、存储、检索、排序和事务均由本项目实现。

```bash
docker build -t minivectordb:local .
docker volume create mv-example
docker run --rm -i --network none --cpus 2 --memory 2g \
  --mount source=mv-example,target=/data minivectordb:local <<'EOF'
{"id":1,"op":"execute","sql":"CREATE TABLE docs (id BIGINT PRIMARY KEY, tag VARCHAR(8), v VECTOR(2))"}
{"id":2,"op":"execute","sql":"BEGIN"}
{"id":3,"op":"execute","sql":"INSERT INTO docs VALUES (1,'甲','[3,4]'),(2,'乙','[0,0]')"}
{"id":4,"op":"execute","sql":"COMMIT"}
{"id":5,"op":"execute","sql":"BEGIN"}
{"id":6,"op":"execute","sql":"DELETE FROM docs WHERE id=1"}
{"id":7,"op":"execute","sql":"ROLLBACK"}
{"id":8,"op":"execute","sql":"SELECT id,L2_DISTANCE(v,'[0,0]') AS d FROM docs WHERE tag='甲' ORDER BY d LIMIT 1","search_mode":"exact"}
{"id":9,"op":"shutdown"}
EOF
docker run --rm -i --network none --mount source=mv-example,target=/data minivectordb:local <<'EOF'
{"id":1,"op":"execute","sql":"SELECT id,tag FROM docs ORDER BY id"}
{"id":2,"op":"shutdown"}
EOF
```

示例使用空卷。第一次查询返回 `[[1,5.0]]`，重启后普通查询返回 `[[1,"甲"],[2,"乙"]]`。协议允许数字的等价 JSON 表示。直接运行二进制时可传 `--data-dir PATH`。每条成功的增删改返回整数 `affected_rows`，语义错误返回 `ok:false` 和错误码，同一连接可继续执行。

标准输入中的简洁 ASCII execute 请求直接解析为 SQL 视图。带转义、Unicode、额外字段等请求交给通用 JSON 解析器。设置 `MV_GENERAL_JSON=1` 可复测通用路径，`MV_PLAIN_MIN_BYTES=4096` 可复测仅对大包启用的方案。

## 精确 TopK 查询

扫描时先用 AVX2 计算单精度平方距离。只有输入指数范围与舍入环境满足误差界，且筛选值严格超过当前堆顶的保守上界，才跳过记录。边界附近、极端数值以及不支持 AVX2 的机器沿用已有双精度与精确比较。设置 `MV_NO_FP_SCREEN=1` 可复测原有路径。诊断模式 `MV_CERT_VERIFY_ALL=1` 会用独立精确整数计算逐条核对筛除结果。

## 数据和查询

每个表有一个 BIGINT 主键，可有 VARCHAR 和一个定长 VECTOR 列。数据库支持建表、多行插入、投影、更新、删除、标量比较与 AND、升降序、LIMIT 和 `CREATE VECTOR INDEX`。字符串长度按 Unicode 码点计，BIGINT 全程保持 64 位整数。向量直接从十进制转换为有限 float32，距离输出为欧氏距离。

主键目录保存每行在日志中的偏移和长度。搜索快照的默认预算为 8 MiB。日志及偏移目录能放入预算时，直接从只读映射中的原始 float32 字节计算距离。较大的日志可按当前就绪行构造连续向量数组，超出预算后逐行读取。等值过滤只读取目标字段以建立分组位置表。每次更新和回滚都会使快照失效。精确 TopK 用有界堆保留命中行，同距时按主键升序。投影可以复用本轮已经算出的距离，同时支持投影另一个查询向量的距离。支持 AVX2 的 CPU 可以并行计算，误差界重叠时按 float32 的精确二进制整数表示再次比较。输入 `ann` 时也执行精确检索。

## 事务和恢复

每个提交帧包含表结构或数据变更，行局部引用保存在主键目录。单个 INSERT 会先验证全部行。全表更新和删除按块写入事务帧，语句保留起始偏移及撤销位置。活动事务能读取本事务的修改。回滚恢复原记录引用并截去未提交尾部。事务内的失败语句不影响此前成功的语句。

提交时写入帧末标记和长度，然后执行 `fdatasync`，成功后才响应。恢复依次校验帧头、长度和帧尾，重建主键目录、表结构和已声明索引，丢弃不完整的尾帧。正常退出先回滚活动事务。恢复过程中再次强杀可继续从头回放相同的提交序列。[Linux 文件同步语义](https://man7.org/linux/man-pages/man2/fsync.2.html)

## 验证

以下命令在 Linux 上按官方题包运行 20 个公开用例。输出目录须是新的目录。

```bash
python3 protocol_check/run.py --image minivectordb:local --output public-results
```

`tests/boundaries.py` 检查 SQL 边界、事务和两种检索模式。`tests/precision.py` 和 `tests/rational_oracle.py` 用十进制中点及有理数距离独立验证排序。`tests/spill.py` 在 48 MiB 进程地址空间内写入 64 MiB 文本、更新整表，并在恢复过程中强杀。三个参数形式的脚本接收可执行文件和输出 JSON 路径。

性能负载由 `tests/make_fixture.py` 生成，需要 NumPy。计时工具 `tests/benchmark.py` 只用 Python 标准库，分别测量写入及查询的整阶段耗时、I/O 和峰值内存，另外核验重启后的全部记录和每个查询返回的主键与距离。正式成绩需要平台隐藏用例、固定基线和同场排名。[公开用例说明](mysqltest/README.md)

`tests/mapped_search.py` 用独立排序验证可变长前缀、未对齐向量、删除后复用主键、回滚与重启，以及一次投影多个距离表达式。性能负载加 `--continuous` 可以生成连续分布的浮点坐标。计时工具加 `--memory-breakdown` 可读取装载、建索引、预热与查询后的匿名内存及文件缓存。

本轮加赛估分需要分别执行组织方的写入和查询参考实现，并与本版使用同一硬件、配额、存储、数据和计量流程。此前报出的 6420.18 和 6435.61 使用了本项目自行编写的扫描实现作为参照，现已撤回。当前可核对的结果是本版自身的耗时、I/O、峰值内存和正确性；官方分母尚待取得。

主键目录与普通排序的记录引用随行数增长。一个请求的返回结果在内存中编码为一行 JSON。日志按事务追加，大量反复更新会增加磁盘占用。并发客户端和断电恢复超出本题的故障模型。本轮 Prompt 的可见对话及验证证据保存在 [agent/conversation.json](agent/conversation.json)。


### Lossless vector journal rows

By default, writes pack a vector only when every original binary32 word can be reconstructed bit for bit from its top twenty bits. Other vectors use the original storage format. The new reader accepts both row types in one journal, including updates, rollbacks and restarts. Set `MV_PACKED_WAL=0` to write only the original format. The previous executable can read journals containing only its original row types.
