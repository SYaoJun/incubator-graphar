/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */

// Write-side compression/layout tuning benchmark for GraphAr Vortex chunks.
// Compares Vortex writer options (compressor, row block size, footer stats)
// against the default writer on:
//   1. ldbc_sample chunk files (small chunks, mixed types).
//   2. Synthetic GraphAr adj-list chunks (256 x 1024 rows, 2x int64).
//   3. A larger 1M-row GraphAr-style edge table (int64 indexes + string).
// Every written file is validated against FileSystem::GetFileRowCount.
#include <algorithm>
#include <chrono>  // NOLINT
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "arrow/api.h"
#include "arrow/filesystem/api.h"

#include "graphar/filesystem.h"
#include "graphar/types.h"
#include "graphar/writer_util.h"

namespace fs = std::filesystem;

static const graphar::Status& AsStatus(const graphar::Status& status) {
  return status;
}

template <typename T>
static graphar::Status AsStatus(const graphar::Result<T>& result) {
  return result.status();
}

static graphar::Status AsStatus(const arrow::Status& status) {
  if (status.ok()) {
    return graphar::Status::OK();
  }
  return graphar::Status::ArrowError(status.ToString());
}

#define CHECK_OK(expr)                                   \
  do {                                                   \
    auto&& status_ = AsStatus(expr);                     \
    if (!status_.ok()) {                                 \
      std::fprintf(stderr, "FAILED: %s (at line %d)\n",  \
                   status_.message().c_str(), __LINE__); \
      std::exit(1);                                      \
    }                                                    \
  } while (0)

static double NowMs() {
  using clock = std::chrono::steady_clock;
  return std::chrono::duration<double, std::milli>(
             clock::now().time_since_epoch())
      .count();
}

struct TableEntry {
  std::string name;
  std::shared_ptr<arrow::Table> table;
};

struct Variant {
  std::string label;
  graphar::FileType file_type;
  std::function<std::shared_ptr<graphar::WriterOptions>()> make_options;
};

struct BenchResult {
  std::string label;
  int64_t files = 0;
  int64_t rows = 0;
  int64_t raw_bytes = 0;
  int64_t file_bytes = 0;
  double write_ms = 0;
  double read_ms = 0;
};

static int64_t ArrayDataBytes(const arrow::ArrayData& data) {
  int64_t bytes = 0;
  for (const auto& buffer : data.buffers) {
    if (buffer != nullptr) {
      bytes += buffer->size();
    }
  }
  for (const auto& child : data.child_data) {
    bytes += ArrayDataBytes(*child);
  }
  if (data.dictionary != nullptr) {
    bytes += ArrayDataBytes(*data.dictionary);
  }
  return bytes;
}

static int64_t TableRawBytes(const std::shared_ptr<arrow::Table>& table) {
  int64_t bytes = 0;
  for (int c = 0; c < table->num_columns(); ++c) {
    const auto& column = table->column(c);
    for (const auto& chunk : column->chunks()) {
      bytes += ArrayDataBytes(*chunk->data());
    }
  }
  return bytes;
}

static std::vector<Variant> MakeVariants() {
  using VC = graphar::WriterOptions::VortexCompressor;
  using Builder = graphar::WriterOptions::VortexOptionBuilder;
  const auto vortex = graphar::FileType::VORTEX;
  std::vector<Variant> variants;
  variants.push_back({"vortex-default", vortex, [] {
                        return std::make_shared<graphar::WriterOptions>();
                      }});
  variants.push_back({"vortex-btrblocks", vortex, [] {
                        return Builder().compressor(VC::btrblocks).build();
                      }});
  variants.push_back({"vortex-btrblocks-nodict", vortex, [] {
                        return Builder()
                            .compressor(VC::btrblocks)
                            .exclude_int_dict_encoding(true)
                            .build();
                      }});
  variants.push_back({"vortex-btrblocks-rb1024", vortex, [] {
                        return Builder()
                            .compressor(VC::btrblocks)
                            .row_block_size(1024)
                            .build();
                      }});
  variants.push_back({"vortex-compact", vortex, [] {
                        return Builder().compressor(VC::compact).build();
                      }});
  variants.push_back({"vortex-compact-fast", vortex, [] {
                        return Builder()
                            .compressor(VC::compact)
                            .pco_level(3)
                            .zstd_level(1)
                            .build();
                      }});
  variants.push_back({"vortex-uncompressed", vortex, [] {
                        return Builder().compressor(VC::uncompressed).build();
                      }});
  variants.push_back({"vortex-default-nostats", vortex, [] {
                        return Builder().enable_statistics(false).build();
                      }});
  variants.push_back({"parquet-zstd", graphar::FileType::PARQUET, [] {
                        return std::make_shared<graphar::WriterOptions>();
                      }});
  return variants;
}

static BenchResult RunVariant(const std::shared_ptr<graphar::FileSystem>& gfs,
                              const std::vector<TableEntry>& entries,
                              const Variant& variant,
                              const std::string& root_dir, int write_reps,
                              int read_reps) {
  const std::string out_dir = root_dir + "/" + variant.label;
  fs::remove_all(out_dir);
  fs::create_directories(out_dir);
  auto options = variant.make_options();

  BenchResult result;
  result.label = variant.label;
  result.files = static_cast<int64_t>(entries.size());
  for (const auto& entry : entries) {
    result.rows += entry.table->num_rows();
    result.raw_bytes += TableRawBytes(entry.table);
  }

  double best_write = 1e18;
  for (int rep = 0; rep <= write_reps; ++rep) {
    double t0 = NowMs();
    for (const auto& entry : entries) {
      const std::string path = out_dir + "/" + entry.name;
      CHECK_OK(
          gfs->WriteTableToFile(entry.table, variant.file_type, path, options));
    }
    double t1 = NowMs();
    if (rep > 0) {
      best_write = std::min(best_write, t1 - t0);
    }
  }
  result.write_ms = best_write;

  // Validate footer row counts and accumulate file sizes.
  for (const auto& entry : entries) {
    const std::string path = out_dir + "/" + entry.name;
    auto count = gfs->GetFileRowCount(path, variant.file_type);
    CHECK_OK(count);
    if (count.value() != entry.table->num_rows()) {
      std::fprintf(stderr,
                   "RowCount mismatch for %s: %" PRId64 " vs %" PRId64 "\n",
                   path.c_str(), count.value(), entry.table->num_rows());
      std::exit(1);
    }
    result.file_bytes += static_cast<int64_t>(fs::file_size(path));
  }

  double best_read = 1e18;
  for (int rep = 0; rep <= read_reps; ++rep) {
    double t0 = NowMs();
    int64_t rows = 0;
    for (const auto& entry : entries) {
      const std::string path = out_dir + "/" + entry.name;
      auto maybe_table = gfs->ReadFileToTable(path, variant.file_type);
      CHECK_OK(maybe_table);
      rows += maybe_table.value()->num_rows();
    }
    double t1 = NowMs();
    if (rep > 0) {
      best_read = std::min(best_read, t1 - t0);
    }
    if (rows != result.rows) {
      std::fprintf(stderr,
                   "Read row total mismatch: %" PRId64 " vs %" PRId64 "\n",
                   rows, result.rows);
      std::exit(1);
    }
  }
  result.read_ms = best_read;
  return result;
}

static void PrintResults(const char* title,
                         const std::vector<BenchResult>& results) {
  const BenchResult& base = results.front();
  std::printf("== %s ==\n", title);
  std::printf("%-26s %6s %9s %8s %8s %7s %9s %11s %7s %9s %7s\n", "variant",
              "files", "rows", "rawMB", "sizeMB", "raw/sz", "sizeVsDef",
              "write(ms)", "wrVsDef", "read(ms)", "rdVsDef");
  for (const auto& r : results) {
    const double raw_mb = static_cast<double>(r.raw_bytes) / 1048576.0;
    const double size_mb = static_cast<double>(r.file_bytes) / 1048576.0;
    const double ratio =
        r.file_bytes > 0 ? static_cast<double>(r.raw_bytes) / r.file_bytes : 0;
    const double size_vs =
        base.file_bytes > 0
            ? static_cast<double>(r.file_bytes) / base.file_bytes
            : 1.0;
    const double wr_vs = r.write_ms > 0 ? base.write_ms / r.write_ms : 1.0;
    const double rd_vs = r.read_ms > 0 ? base.read_ms / r.read_ms : 1.0;
    std::printf("%-26s %6" PRId64 " %9" PRId64
                " %8.2f %8.2f %6.2fx %8.2fx %11.2f "
                "%6.2fx %9.2f %6.2fx\n",
                r.label.c_str(), r.files, r.rows, raw_mb, size_mb, ratio,
                size_vs, r.write_ms, wr_vs, r.read_ms, rd_vs);
  }
}

static std::vector<TableEntry> LoadLdbcSample(
    const std::shared_ptr<graphar::FileSystem>& gfs,
    const std::string& data_root) {
  const std::string parquet_root = data_root + "/ldbc_sample/parquet";
  std::vector<std::string> rel_paths;
  for (auto& entry : fs::recursive_directory_iterator(parquet_root)) {
    if (!entry.is_regular_file()) {
      continue;
    }
    if (entry.path().extension() == ".yml") {
      continue;
    }
    if (entry.file_size() == 8) {
      continue;
    }
    rel_paths.push_back(fs::relative(entry.path(), parquet_root).string());
  }
  std::sort(rel_paths.begin(), rel_paths.end());
  std::vector<TableEntry> tables;
  tables.reserve(rel_paths.size());
  for (const auto& rel : rel_paths) {
    auto maybe = gfs->ReadFileToTable(parquet_root + "/" + rel,
                                      graphar::FileType::PARQUET);
    CHECK_OK(maybe);
    std::string name = rel;
    std::replace(name.begin(), name.end(), '/', '_');
    tables.push_back({std::move(name), maybe.value()});
  }
  return tables;
}

static std::vector<TableEntry> MakeSmallIntChunks(int num_chunks,
                                                  int rows_per_chunk) {
  std::mt19937_64 rng(42);
  std::uniform_int_distribution<int64_t> dst_dist(0, 1000000);
  std::vector<TableEntry> tables;
  tables.reserve(num_chunks);
  int64_t global_edge = 0;
  auto schema = arrow::schema(
      {arrow::field("_graphArEdgeIndex", arrow::int64()),
       arrow::field("_graphArAdjacentVertexIndex", arrow::int64())});
  for (int c = 0; c < num_chunks; ++c) {
    std::vector<int64_t> edge_index(rows_per_chunk);
    std::vector<int64_t> adjacent(rows_per_chunk);
    for (int i = 0; i < rows_per_chunk; ++i) {
      edge_index[i] = global_edge++;
      adjacent[i] = dst_dist(rng);
    }
    arrow::Int64Builder edge_builder;
    arrow::Int64Builder adj_builder;
    CHECK_OK(edge_builder.AppendValues(edge_index));
    CHECK_OK(adj_builder.AppendValues(adjacent));
    std::shared_ptr<arrow::Array> edge_array, adj_array;
    CHECK_OK(edge_builder.Finish(&edge_array));
    CHECK_OK(adj_builder.Finish(&adj_array));
    tables.push_back({"chunk" + std::to_string(c),
                      arrow::Table::Make(schema, {edge_array, adj_array})});
  }
  return tables;
}

static TableEntry MakeLargeEdgeTable(int64_t n) {
  std::vector<int64_t> ids(n);
  std::vector<int64_t> src(n);
  std::vector<int64_t> dst(n);
  std::vector<std::string> dates(n);
  std::mt19937_64 rng(7);
  std::uniform_int_distribution<int64_t> vertex_dist(0, 100000);
  std::uniform_int_distribution<int> date_dist(0, 127);
  std::vector<std::string> date_values(128);
  for (int i = 0; i < 128; ++i) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "20%02d-%02d-%02dT12:00:00Z", 10 + i / 12,
                  1 + (i % 12), 1 + (i % 28));
    date_values[i] = buf;
  }
  for (int64_t i = 0; i < n; ++i) {
    ids[i] = i;
    src[i] = i / 32;
    dst[i] = vertex_dist(rng);
    dates[i] = date_values[date_dist(rng)];
  }

  arrow::Int64Builder id_builder;
  arrow::Int64Builder src_builder;
  arrow::Int64Builder dst_builder;
  arrow::StringBuilder date_builder;
  CHECK_OK(id_builder.AppendValues(ids));
  CHECK_OK(src_builder.AppendValues(src));
  CHECK_OK(dst_builder.AppendValues(dst));
  CHECK_OK(date_builder.AppendValues(dates));
  std::shared_ptr<arrow::Array> id_array, src_array, dst_array, date_array;
  CHECK_OK(id_builder.Finish(&id_array));
  CHECK_OK(src_builder.Finish(&src_array));
  CHECK_OK(dst_builder.Finish(&dst_array));
  CHECK_OK(date_builder.Finish(&date_array));

  auto schema = arrow::schema(
      {arrow::field("_graphArEdgeIndex", arrow::int64()),
       arrow::field("_graphArSrcVertexIndex", arrow::int64()),
       arrow::field("_graphArAdjacentVertexIndex", arrow::int64()),
       arrow::field("creationDate", arrow::utf8())});
  return {"edges_1m", arrow::Table::Make(schema, {id_array, src_array,
                                                  dst_array, date_array})};
}

int main() {
  auto arrow_fs = std::make_shared<arrow::fs::LocalFileSystem>();
  auto gfs = std::make_shared<graphar::FileSystem>(arrow_fs);
  const char* test_data = std::getenv("GAR_TEST_DATA");
  const std::string data_root = test_data != nullptr ? test_data : "testing";
  const std::string out_root = "/tmp/graphar_vortex_write_bench";
  fs::remove_all(out_root);
  fs::create_directories(out_root);
  auto variants = MakeVariants();

  auto ldbc_tables = LoadLdbcSample(gfs, data_root);
  std::vector<BenchResult> ldbc_results;
  for (const auto& variant : variants) {
    ldbc_results.push_back(
        RunVariant(gfs, ldbc_tables, variant, out_root + "/ldbc", 2, 3));
    std::fprintf(stderr, "[ldbc] done %s\n", variant.label.c_str());
  }
  PrintResults("ldbc_sample chunks (small chunks, mixed types)", ldbc_results);
  std::printf("\n");

  auto chunk_tables = MakeSmallIntChunks(256, 1024);
  std::vector<BenchResult> chunk_results;
  for (const auto& variant : variants) {
    chunk_results.push_back(
        RunVariant(gfs, chunk_tables, variant, out_root + "/chunks", 2, 3));
    std::fprintf(stderr, "[chunks] done %s\n", variant.label.c_str());
  }
  PrintResults("synthetic GraphAr adj chunks (256 x 1024 rows, 2x int64)",
               chunk_results);
  std::printf("\n");

  std::vector<TableEntry> large_tables = {MakeLargeEdgeTable(1 << 20)};
  std::vector<BenchResult> large_results;
  for (const auto& variant : variants) {
    large_results.push_back(
        RunVariant(gfs, large_tables, variant, out_root + "/large", 2, 5));
    std::fprintf(stderr, "[large] done %s\n", variant.label.c_str());
  }
  PrintResults("synthetic large edge table (1M rows, 3x int64 + utf8)",
               large_results);

  fs::remove_all(out_root);
  return 0;
}
