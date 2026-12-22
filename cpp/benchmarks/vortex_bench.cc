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

// Parquet vs Vortex read/write micro-benchmark using the GraphAr FileSystem
// API: a 1M-row synthetic table plus the ldbc_sample chunk files.
#include <algorithm>
#include <chrono>  // NOLINT
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "arrow/api.h"
#include "arrow/filesystem/api.h"

#include "graphar/filesystem.h"
#include "graphar/types.h"
#include "graphar/writer_util.h"

namespace fs = std::filesystem;

#define CHECK_OK(expr)                                        \
  do {                                                        \
    auto&& status_or_ = (expr);                               \
    if (!(status_or_).ok()) {                                 \
      std::fprintf(stderr, "FAILED: %s (at line %d)\n",       \
                   (status_or_).message().c_str(), __LINE__); \
      std::exit(1);                                           \
    }                                                         \
  } while (0)

static double NowMs() {
  using clock = std::chrono::steady_clock;
  return std::chrono::duration<double, std::milli>(
             clock::now().time_since_epoch())
      .count();
}

static std::shared_ptr<arrow::Table> MakeTable(int64_t n) {
  // id: int64 0..n-1
  std::vector<int64_t> ids(n);
  std::iota(ids.begin(), ids.end(), 0);

  // name: random 12-char lowercase string
  std::mt19937_64 rng(42);
  std::vector<std::string> names(n);
  for (auto& name : names) {
    name.resize(12);
    for (auto& c : name) {
      c = static_cast<char>('a' + rng() % 26);
    }
  }

  // score: random double
  std::uniform_real_distribution<double> dist(0.0, 1.0);
  std::vector<double> scores(n);
  for (auto& score : scores) {
    score = dist(rng);
  }

  arrow::Int64Builder id_builder;
  arrow::StringBuilder name_builder;
  arrow::DoubleBuilder score_builder;
  CHECK_OK(id_builder.AppendValues(ids));
  CHECK_OK(name_builder.AppendValues(names));
  CHECK_OK(score_builder.AppendValues(scores));

  std::shared_ptr<arrow::Array> id_array, name_array, score_array;
  CHECK_OK(id_builder.Finish(&id_array));
  CHECK_OK(name_builder.Finish(&name_array));
  CHECK_OK(score_builder.Finish(&score_array));

  auto schema = arrow::schema({arrow::field("id", arrow::int64()),
                               arrow::field("name", arrow::utf8()),
                               arrow::field("score", arrow::float64())});
  return arrow::Table::Make(schema, {id_array, name_array, score_array});
}

static void BenchLargeTable(const std::shared_ptr<graphar::FileSystem>& gfs,
                            const std::shared_ptr<arrow::Table>& table,
                            const std::string& dir) {
  auto options = std::make_shared<graphar::WriterOptions>();
  fs::create_directories(dir);

  struct Case {
    const char* label;
    graphar::FileType type;
    std::string path;
  };
  std::vector<Case> cases = {
      {"parquet", graphar::FileType::PARQUET, dir + "/data.parquet"},
      {"vortex", graphar::FileType::VORTEX, dir + "/data.vortex"},
  };

  std::printf("== 1M rows x 3 cols (int64, utf8x12, double) ==\n");
  for (auto& c : cases) {
    const int write_reps = 3;
    double best_write = 1e18;
    for (int i = 0; i <= write_reps; ++i) {
      auto t0 = NowMs();
      auto st = gfs->WriteTableToFile(table, c.type, c.path, options);
      auto t1 = NowMs();
      CHECK_OK(st);
      if (i > 0) {
        best_write = std::min(best_write, t1 - t0);
      }
    }
    double size_mb = static_cast<double>(fs::file_size(c.path)) / 1048576.0;

    const int read_reps = 5;
    double best_read = 1e18;
    int64_t rows = 0;
    for (int i = 0; i <= read_reps; ++i) {
      auto t0 = NowMs();
      auto result = gfs->ReadFileToTable(c.path, c.type);
      auto t1 = NowMs();
      CHECK_OK(result.status());
      rows = result.value()->num_rows();
      if (i > 0) {
        best_read = std::min(best_read, t1 - t0);
      }
    }
    std::printf("%-8s rows=%" PRId64
                " size=%.2f MB | write=%6.1f ms (%6.1f MB/s) | "
                "read=%6.1f ms (%6.1f MB/s)\n",
                c.label, rows, size_mb, best_write,
                size_mb * 1000.0 / best_write, best_read,
                size_mb * 1000.0 / best_read);
  }
}

static void BenchLdbcSample(const std::shared_ptr<graphar::FileSystem>& gfs,
                            const std::string& data_root) {
  const std::string parquet_root = data_root + "/ldbc_sample/parquet";
  const std::string vortex_root = data_root + "/ldbc_sample/vortex";

  // Collect chunk files (skip yml metadata and 8-byte count/offset files)
  std::vector<std::string> rel_paths;
  for (auto& entry : fs::recursive_directory_iterator(parquet_root)) {
    if (!entry.is_regular_file())
      continue;
    if (entry.path().extension() == ".yml")
      continue;
    if (entry.file_size() == 8)
      continue;
    rel_paths.push_back(fs::relative(entry.path(), parquet_root).string());
  }
  std::sort(rel_paths.begin(), rel_paths.end());

  struct Case {
    const char* label;
    graphar::FileType type;
    std::string root;
  };
  std::vector<Case> cases = {
      {"parquet", graphar::FileType::PARQUET, parquet_root},
      {"vortex", graphar::FileType::VORTEX, vortex_root},
  };

  std::printf("== ldbc_sample (%zu chunk files, in-memory page cache) ==\n",
              rel_paths.size());
  for (auto& c : cases) {
    const int reps = 5;
    double best_total = 1e18;
    int64_t total_rows = 0;
    for (int i = 0; i <= reps; ++i) {
      auto t0 = NowMs();
      for (auto& rel : rel_paths) {
        auto result = gfs->ReadFileToTable(c.root + "/" + rel, c.type);
        CHECK_OK(result.status());
        total_rows = result.value()->num_rows();
      }
      auto t1 = NowMs();
      if (i > 0) {
        best_total = std::min(best_total, t1 - t0);
      }
    }
    int64_t total_bytes = 0;
    for (auto& rel : rel_paths) {
      total_bytes += static_cast<int64_t>(fs::file_size(c.root + "/" + rel));
    }
    double size_mb = static_cast<double>(total_bytes) / 1048576.0;
    std::printf(
        "%-8s files=%zu total_size=%.2f MB | read_all=%6.2f ms (%.2f ms/file) "
        "rows=%" PRId64 "\n",
        c.label, rel_paths.size(), size_mb, best_total,
        best_total / static_cast<double>(rel_paths.size()), total_rows);
  }
}

int main() {
  auto arrow_fs = std::make_shared<arrow::fs::LocalFileSystem>();
  auto gfs = std::make_shared<graphar::FileSystem>(arrow_fs);
  const std::string dir = "/tmp/graphar_vortex_bench";

  auto table = MakeTable(1 << 20);
  BenchLargeTable(gfs, table, dir);
  std::printf("\n");
  const char* test_data = std::getenv("GAR_TEST_DATA");
  BenchLdbcSample(gfs, test_data != nullptr ? test_data : "testing");
  fs::remove_all(dir);
  return 0;
}
