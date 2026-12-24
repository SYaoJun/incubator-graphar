# C++ 文件格式 Adapter 层设计

> 范围：仅 `cpp/` 目录。目标是在支持多种物理文件格式（Parquet / CSV / ORC / Vortex / 未来新格式）时，让上层图语义代码不感知具体格式，并把「存储后端」与「文件格式」两个正交维度解耦。

## 1. 背景与现状

### 1.1 两个正交维度

| 维度 | 含义 | 当前实现 |
| --- | --- | --- |
| 存储后端 | 字节存在哪里 | `arrow::fs::FileSystem`（local / S3 / HDFS / GCS），由 `FileSystemFromUriOrPath()` 创建 |
| 文件格式 | 字节如何编码 | `FileType` 枚举（`cpp/src/graphar/types.h`），值来自元数据 `PropertyGroup::GetFileType()` / `AdjacentList::GetFileType()` |

理想情况下，上层只依赖 `arrow::Table` + 元数据里的 `FileType`，两者都不感知。

### 1.2 现状分层（基于 `0301_vortex` 分支）

```
GraphInfo / VertexIter / VerticesCollection   (high-level/graph_reader.cc)
        │  从元数据取 FileType，不调用具体格式 API
        ▼
ChunkReader / ChunkWriter / reader_util       (arrow/chunk_reader.cc, chunk_writer.cc)
        │  fs->ReadFileToTable(path, file_type, ...)
        │  fs->WriteTableToFile(table, file_type, path, options)
        ▼
graphar::FileSystem                            (filesystem.h / filesystem.cc)
        ├── arrow_fs_  → 存储后端（local / S3 / ...）
        └── FileType 分发 → Parquet / CSV / ORC / Vortex 的具体实现
```

上层已经基本做到格式无关，格式相关的代码集中在 `cpp/src/graphar/filesystem.cc`：

- `FileSystem::GetFileFormat()`（`:341`）返回 Arrow Dataset 的 `FileFormat`，Vortex 不在其中（注释写明单独处理）。
- `FileSystem::ReadFileToTable(path, file_type, column_indices)`（`:360`）：Vortex 走 `vortex::VortexFile::Open`，其余**直接固定走 `parquet::arrow::FileReaderBuilder`**，并未真正按 `file_type` 分发。
- `FileSystem::ReadFileToTable(path, file_type, FilterOptions)`（`:419`）：Vortex 走 filter/projection pushdown，其余走 Arrow Dataset `FileSystemDatasetFactory`。
- `FileSystem::WriteTableToFile()`（`:570`）：`switch (file_type)` 分别处理 CSV / PARQUET / ORC（`ARROW_ORC`）/ VORTEX（`GRAPHAR_VORTEX`）。
- 本分支新增的元数据方法：`GetFileRowCount()`（`:680`，仅 VORTEX/PARQUET）、`GetFileStatistics()`（`:711`，仅 VORTEX）、`InspectFile()`（`:736`，PARQUET/VORTEX 各一套）。
- `cpp/src/graphar/writer_util.h` 中 `WriterOptions` 集中承载 `CSVOption` / `ParquetOption` / `ORCOption` / `VortexOption` 及各 getter/builder。
- `cpp/CMakeLists.txt`：USE_VORTEX（`:54`）控制 `GRAPHAR_VORTEX` 宏与 `vortex` 链接（`:365`、`:445`、`:676`）；`ARROW_ORC` 控制 ORC。

### 1.3 现状问题

1. **双职责耦合**：`FileSystem` 同时承担存储后端与文件格式编码，新增格式必须修改同一个类，且格式分发逻辑分散在 7 处 `if`/`switch`。
2. **编译期能力绑定**：`#ifdef GRAPHAR_VORTEX` / `#ifdef ARROW_ORC` 使"是否支持某格式"成为二进制构建属性，上层无法在运行时查询。
3. **能力差异向上泄露**：`GetFileRowCount` 对不支持的格式返回 `Status::Invalid`，`GetFileStatistics` 对非 Vortex 返回空 vector，`InspectFile` 内部按格式分支；调用方必须知道格式细节才能安全调用。
4. **分发不一致**：`ReadFileToTable(..., column_indices)` 对非 Vortex 路径硬编码 Parquet reader，与 `ReadFileToTable(..., FilterOptions)` 的 Arrow Dataset 路径行为不统一。
5. **IO 契约冲突**：Vortex 通过 `vortex::VortexFile::Open(path)` 和 `write_options.WriteArrayStream(c_stream, path)` 直接使用裸路径并自行管理 I/O（`filesystem.cc:610` 先 `output_stream->Close()`），绕过了 `arrow_fs_`；这意味着 Vortex 目前无法自然复用到 S3/HDFS 等 `arrow::fs::FileSystem` 后端。
6. **选项膨胀**：`WriterOptions` 随格式增加不断堆积格式专属字段与 getter，且格式选项的校验分散在 `filesystem.cc` 的 `detail::ApplyVortexWriteOptions` 等处。

## 2. 设计目标

- **G1**：上层（`high-level/`、`arrow/chunk_reader.*`、`arrow/chunk_writer.*`、`reader_util.*`）不出现任何格式判断与格式 SDK 头文件。
- **G2**：新增格式只需"新增一个 adapter 实现 + 注册 + 元数据 `FileType` 扩展"，不改上层。
- **G3**：格式能力（过滤下推、投影下推、footer 统计、行数、远程 IO）可运行时查询，能力缺失是显式、可预期的，而不是靠错误码试探。
- **G4**：存储后端与文件格式可自由组合（至少在接口契约上不互相阻塞）。
- **G5**：第一阶段保持 `FileSystem` 现有公开签名不变，兼容既有调用方与测试。

## 3. 抽象设计

### 3.1 核心接口：`FileFormatAdapter`

新增 `cpp/src/graphar/format_adapter.h`（或 `cpp/src/graphar/formats/format_adapter.h`），放在 `graphar` 命名空间：

```cpp
enum class FormatCapability : uint32_t {
  kNone = 0,
  kProjectionPushdown = 1 << 0,   // 读取时可按列裁剪
  kFilterPushdown = 1 << 1,       // 读取时可下推行过滤
  kFooterRowCount = 1 << 2,       // 无需解码数据即可得到行数
  kFooterStatistics = 1 << 3,     // footer 含列级统计信息
  kInspect = 1 << 4,              // 可输出人类可读的元数据摘要
  kStreamIO = 1 << 5,             // 支持通过 arrow::io 流读写（可搭配任意 arrow_fs_）
};

struct FormatReadOptions {
  std::vector<int> column_indices;          // 空表示全列
  util::FilterOptions filter_options;       // 行过滤 + 列名投影
};

class FileFormatAdapter {
 public:
  virtual ~FileFormatAdapter() = default;
  virtual FileType type() const noexcept = 0;
  virtual uint32_t capabilities() const noexcept = 0;

  bool Has(FormatCapability cap) const noexcept {
    return (capabilities() & static_cast<uint32_t>(cap)) != 0;
  }

  // 统一读接口：返回一个 Arrow Table；投影/过滤由 adapter 按能力尽量下推，
  // 不支持下推时在 adapter 内部用 Arrow compute 完成等价语义。
  virtual Result<std::shared_ptr<arrow::Table>> Read(
      const std::string& path, const FormatReadOptions& options) const = 0;

  // 统一写接口：options 为通用 WriterOptions 载体，格式专属选项由各 adapter 解析。
  virtual Status Write(const std::shared_ptr<arrow::Table>& table,
                       const std::string& path,
                       const std::shared_ptr<WriterOptions>& options) const = 0;

  // 可选能力；不支持时返回 Status::NotImplemented（与 Has() 一致）。
  virtual Result<int64_t> GetRowCount(const std::string& path) const;
  virtual Result<std::vector<FileStatistic>> GetStatistics(
      const std::string& path) const;
  virtual Result<std::string> Inspect(const std::string& path) const;
};
```

设计要点：

- **统一读接口**：把现在的两个 `ReadFileToTable` 重载合并为一个内部调用，消除 `column_indices` 与 `FilterOptions` 两条路径行为不一致的问题；`FileSystem` 的对外两个重载都转换为 `FormatReadOptions` 后委派给同一个 `Read()`。
- **能力位而非 `if (type == ...)`**：上层若要下推或读 footer，先查 `Has(FormatCapability::...)`；不支持时由 adapter 回退（例如 CSV 没有 footer 统计则返回 `Status::NotImplemented`）。
- **格式选项**：`WriterOptions` 保留为通用载体（含各格式 option 字段），但解析与校验归各 adapter（如 `detail::ApplyVortexWriteOptions` 迁入 `VortexFormatAdapter`）。后续可演进为 `std::any format_options`，进一步隔离 `writer_util.h`。

### 3.2 工厂与注册：`FileFormatRegistry`

```cpp
class FileFormatRegistry {
 public:
  static FileFormatRegistry& Instance();

  // 由各 adapter 源文件在静态初始化或显式 RegisterBuiltinFormats() 中注册
  void Register(std::shared_ptr<FileFormatAdapter> adapter);
  Result<std::shared_ptr<FileFormatAdapter>> Get(FileType type) const;
  std::vector<FileType> SupportedTypes() const;

 private:
  std::unordered_map<FileType, std::shared_ptr<FileFormatAdapter>> adapters_;
};
```

- 注册按编译宏条件执行，例如：
  - 总是注册 `ParquetFormatAdapter`、`CsvFormatAdapter`；
  - `#ifdef ARROW_ORC` 注册 `OrcFormatAdapter`；
  - `#ifdef GRAPHAR_VORTEX` 注册 `VortexFormatAdapter`。
- `Get(FileType)` 找不到时返回 `Status::NotImplemented("Unsupported file type ...")`，调用方可以通过 `SupportedTypes()` 或 `Has()` 在运行时判断能力，而不是感知编译宏。
- 也可提供 `Register(FileType, Factory)` 的工厂函数形式，便于测试注入 mock adapter。

### 3.3 `FileSystem` 的角色收敛

改造后 `FileSystem` 只保留两项职责：

1. **存储后端**：持有 `arrow_fs_`，提供 `ReadFileToValue` / `WriteValueToFile` / `CopyFile` / `GetFileNumOfDir` / `WriteLabelTableToFile` 等纯存储操作。
2. **格式路由**：把 `ReadFileToTable` / `WriteTableToFile` / `GetFileRowCount` / `GetFileStatistics` / `InspectFile` 按 `FileType` 委派给 `FileFormatRegistry::Get(file_type)`。

公开方法签名**全部保持不变**（G5），`FileSystem` 退化为薄委派层，例如：

```cpp
Result<std::shared_ptr<arrow::Table>> FileSystem::ReadFileToTable(
    const std::string& path, FileType file_type,
    const util::FilterOptions& options) const noexcept {
  GAR_ASSIGN_OR_RAISE(auto adapter, FileFormatRegistry::Instance().Get(file_type));
  return adapter->Read(path, { {}, options });
}
```

`WriteTableToFile` 中通用的 `CreateDir` + `OpenOutputStream` 前置逻辑要下移到 adapter 或保留为可选默认实现：

- 对基于 `arrow::io` 流的 adapter（Parquet/CSV/ORC）：复用 `arrow_fs_->OpenOutputStream(path)`。
- 对自管 I/O 的 adapter（当前 Vortex）：跳过 `arrow_fs_` 打开，直接用路径（见 3.4 的演进说明）。
- 因此 adapter 的 `Read`/`Write` 需要拿到 `FileSystem&`（或 `arrow::fs::FileSystem&`）以便按需打开流，而不是只拿到裸路径字符串。推荐签名改为：

```cpp
virtual Result<std::shared_ptr<arrow::Table>> Read(
    const std::string& path, const FormatReadOptions& options,
    const arrow::fs::FileSystem& arrow_fs) const = 0;
virtual Status Write(const std::shared_ptr<arrow::Table>& table,
                     const std::string& path,
                     const std::shared_ptr<WriterOptions>& options,
                     const arrow::fs::FileSystem& arrow_fs) const = 0;
```

### 3.4 IO 契约与 Vortex 的迁移

当前 Vortex 的 `vortex::VortexFile::Open(path)` / `write_options.WriteArrayStream(c_stream, path)` 只接受本地路径，且绕开 `arrow_fs_`。分两步处理：

- **阶段一（不阻塞抽象落地）**：保留 `FileSystem` 传入的 `path` 与 `arrow_fs` 两个参数；`VortexFormatAdapter` 仍用路径直开，并在 `capabilities()` 中**不设置** `kStreamIO`，同时可设 `kRemoteIO` 为不支持（若 `arrow_fs` 非本地则显式报错）。这样抽象成立且行为与现状一致。
- **阶段二（格式 × 存储自由组合）**：把 `vortex` 的文件读写接到 `arrow::io::RandomAccessFile` / `OutputStream`（或 Vortex 提供的自定义 IO 接口），设置 `kStreamIO`，即可与 S3/HDFS 等任意 `arrow_fs_` 组合。

`FormatCapability::kStreamIO` 使上层/调用方能在运行时预知该限制。

### 3.5 `WriteLabelTableToFile` 的定位

`filesystem.cc:641` 的 `WriteLabelTableToFile` 固定写 Parquet（label 表是图格式内部约定，不属于 `PropertyGroup` 的 `file_type`）。建议保持其现状，并在文档中注明它是"格式固定为 Parquet 的内部元数据写入"，避免误纳入通用 adapter 路由。

## 4. 改造后的分层

```
GraphInfo / VertexIter / VerticesCollection   (无格式分支)
        ▼
ChunkReader / ChunkWriter / reader_util       (无格式分支，仅从元数据取 FileType)
        ▼
graphar::FileSystem                            (存储后端 + 按 FileType 路由)
        ├── arrow_fs_                          → local / S3 / HDFS / ...
        └── FileFormatRegistry::Get(FileType)
                ├── ParquetFormatAdapter
                ├── CsvFormatAdapter
                ├── OrcFormatAdapter      (#ifdef ARROW_ORC)
                └── VortexFormatAdapter   (#ifdef GRAPHAR_VORTEX)
```

新增一种格式（例如 `FileType::LANCET`）的改动面：

1. `cpp/src/graphar/types.h`：枚举加值及字符串映射。
2. `cpp/src/graphar/formats/lancet_format_adapter.{h,cc}`：实现 `FileFormatAdapter` 并注册。
3. `cpp/CMakeLists.txt`：可选依赖开关与源文件列表。
4. 测试：新增 adapter 单测 + 能力矩阵用例。

**上层 `chunk_reader.*` / `chunk_writer.*` / `high-level/` 零改动。**

## 5. 分阶段落地计划

| 阶段 | 内容 | 兼容性 |
| --- | --- | --- |
| P1 | 抽出 `FileFormatAdapter` 与 `FileFormatRegistry`；把 `filesystem.cc` 中 Parquet/CSV/ORC/Vortex 的读写实现分别迁入对应 adapter；`FileSystem` 改为委派；统一两个 `ReadFileToTable` 重载到同一个 `Read()` | `FileSystem` 公开签名不变，现有测试应全绿 |
| P2 | 把 `GetFileRowCount` / `GetFileStatistics` / `InspectFile` 迁入 adapter，能力通过 `Has()` 暴露；统一用 `Status::NotImplemented` 表达不支持 | 现有行为保持（PARQUET/VORTEX 能力不变，其他格式明确返回 NotImplemented） |
| P3 | 格式选项从 `WriterOptions` 逐步解耦（adapter 自带 options 解析/校验）；`VortexFormatAdapter` 接入 `arrow::io` 流，补齐 `kStreamIO` | 新增可选能力，不破坏既有 API |
| P4 | 上层 reader/writer 中若存在按格式推断默认选项或列类型的逻辑，改为查询能力位 | 消除剩余格式泄露 |

## 6. 测试策略

- **Adapter 单测**（`cpp/test/`）：每种格式单独测试 read（全列 / 投影 / 过滤）、write、错误路径；使用 `GAR_TEST_DATA` 指向测试数据集，不在代码中硬编码本地路径。
- **能力矩阵测试**：遍历 `FileFormatRegistry::Instance().SupportedTypes()`，对每个类型校验 `Has()` 与 `GetRowCount()`/`GetStatistics()` 的返回是否一致（支持则有值，不支持则 `NotImplemented`）。
- **回归**：当前 `ctest` 全量用例（本分支 37 个）在 P1/P2 后必须全绿；重点覆盖 `ChunkInfoReader`、`ArrowChunkReader`、`ArrowChunkWriter`、`Graph`、`test_vortex`。
- **编译矩阵**：`USE_VORTEX=ON/OFF`、`ARROW_ORC=ON/OFF` 四种组合下均能编译且 `SupportedTypes()` 与编译宏一致。
- **注入测试**：通过 `FileFormatRegistry::Register()` 注入 mock adapter，验证 `FileSystem` 仅做路由、不接触格式实现。

## 7. 风险与开放问题

1. **Vortex 与 `arrow_fs_` 的 IO 统一**：依赖 Vortex C++ API 是否支持自定义 IO；若不支持，阶段一需明确限制本地路径，避免 S3 上静默失败。
2. **性能**：统一 `FormatReadOptions` 后需确保 Parquet/Arrow Dataset 路径仍能走 row-group 过滤与列投影，不因多一层抽象丢失下推；建议用现有 benchmark（含 `vortex_write_bench`）做前后对比。
3. **错误语义**：现有 `Status::Invalid` / `Status::NotImplemented` 混用；抽象层应统一约定"能力不支持 → NotImplemented，数据/参数错误 → Invalid / IOError"。
4. **线程安全**：`FileFormatRegistry` 若支持运行时注册，需加锁或限定为启动期注册；推荐 `Register` 仅在初始化阶段调用，运行期只读。
5. **ABI / 头文件依赖**：`format_adapter.h` 不应 include `vortex/*` 或 `arrow/adapters/orc/*`，所有第三方格式头文件只出现在对应 adapter 的 `.cc` 中，避免把可选依赖泄露给 `graphar` 的公共头文件。

## 8. 目录结构建议

```
cpp/src/graphar/
├── filesystem.h / filesystem.cc          # 存储后端 + 路由（薄层）
├── format_adapter.h                      # FileFormatAdapter / FormatCapability / Registry 声明
├── format_adapter.cc                     # Registry 实现 + RegisterBuiltinFormats()
└── formats/
    ├── parquet_format_adapter.{h,cc}
    ├── csv_format_adapter.{h,cc}
    ├── orc_format_adapter.{h,cc}         # #ifdef ARROW_ORC
    └── vortex_format_adapter.{h,cc}      # #ifdef GRAPHAR_VORTEX
```
