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

// Pushdown benchmark for GraphAr FileSystem::ReadFileToTable filter and column
// selection on Parquet vs Vortex: full read vs filter/projection pushdown.
#include <algorithm>
#include <chrono>  // NOLINT
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "arrow/api.h"
#include "arrow/compute/api.h"
#include "arrow/filesystem/api.h"

#include "graphar/expression.h"
#include "graphar/filesystem.h"
#include "graphar/reader_util.h"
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
  std::vector<int64_t> ids(n);
  std::iota(ids.begin(), ids.end(), 0);
  std::mt19937_64 rng(42);
  std::vector<std::string> names(n);
  for (auto& name : names) {
    name.resize(12);
    for (auto& c : name) {
      c = static_cast<char>('a' + rng() % 26);
    }
  }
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

struct Result {
  double ms;
  int64_t rows;
  int cols;
};

struct CaseResult {
  std::string name;
  Result result;
};

static Result Measure(const std::function<void(int64_t*, int*)>& fn,
                      int reps = 5) {
  double best = 1e18;
  int64_t rows = 0;
  int cols = 0;
  for (int i = 0; i <= reps; ++i) {
    int64_t r = 0;
    int c = 0;
    auto t0 = NowMs();
    fn(&r, &c);
    auto t1 = NowMs();
    if (i > 0) {
      best = std::min(best, t1 - t0);
    }
    rows = r;
    cols = c;
  }
  return {best, rows, cols};
}

static std::shared_ptr<arrow::Table> MemoryGreaterEqual(
    const std::shared_ptr<arrow::Table>& full, int64_t threshold) {
  auto key = arrow::Datum(std::make_shared<arrow::Int64Scalar>(threshold));
  auto mask = arrow::compute::CallFunction(
      "greater_equal", {arrow::Datum(full->column(0)), key});
  CHECK_OK(mask.status());
  std::vector<std::shared_ptr<arrow::ChunkedArray>> filtered_cols;
  std::vector<std::shared_ptr<arrow::Field>> fields;
  for (int i = 0; i < full->num_columns(); ++i) {
    auto col = full->column(i);
    auto type = col->type();
    auto field = full->schema()->field(i);
    if (type->id() == arrow::Type::STRING_VIEW) {
      // arrow::compute::Take lacks a string_view kernel; cast first.
      auto cast = arrow::compute::Cast(arrow::Datum(col), arrow::utf8());
      CHECK_OK(cast.status());
      col = cast->chunked_array();
      field = arrow::field(field->name(), arrow::utf8());
    }
    auto filtered = arrow::compute::Filter(arrow::Datum(col), *mask);
    CHECK_OK(filtered.status());
    filtered_cols.push_back(filtered->chunked_array());
    fields.push_back(field);
  }
  int64_t out_rows = filtered_cols.empty() ? 0 : filtered_cols[0]->length();
  return arrow::Table::Make(arrow::schema(fields), filtered_cols, out_rows);
}

int main() {
  auto arrow_fs = std::make_shared<arrow::fs::LocalFileSystem>();
  auto gfs = std::make_shared<graphar::FileSystem>(arrow_fs);
  const std::string dir = "/tmp/graphar_vortex_pushdown_bench";
  fs::create_directories(dir);

  const int64_t n = 1 << 20;
  auto table = MakeTable(n);
  auto write_options = std::make_shared<graphar::WriterOptions>();

  struct Fmt {
    const char* label;
    graphar::FileType type;
    std::string path;
  };
  std::vector<Fmt> fmts = {
      {"parquet", graphar::FileType::PARQUET, dir + "/data.parquet"},
      {"vortex", graphar::FileType::VORTEX, dir + "/data.vortex"},
  };
  for (auto& f : fmts) {
    CHECK_OK(gfs->WriteTableToFile(table, f.type, f.path, write_options));
  }

  const int64_t rows_gt_500000 = n - 500001;
  const int64_t rows_ge_999000 = n - 999000;
  auto filter_gt_500000 = graphar::_GreaterThan(
      graphar::_Property("id"), graphar::_Literal(int64_t{500000}));
  auto filter_ge_999000 = graphar::_GreaterEqual(
      graphar::_Property("id"), graphar::_Literal(int64_t{999000}));

  // Each format runs the same ordered list of cases.
  std::vector<std::vector<CaseResult>> per_fmt;

  for (auto& f : fmts) {
    std::vector<CaseResult> results;

    results.push_back({"full_read", Measure([&](int64_t* rows, int* cols) {
                         auto res = gfs->ReadFileToTable(f.path, f.type);
                         CHECK_OK(res.status());
                         *rows = res.value()->num_rows();
                         *cols = res.value()->num_columns();
                       })});

    results.push_back({"proj_id / index overload (vortex old path)",
                       Measure([&](int64_t* rows, int* cols) {
                         auto res = gfs->ReadFileToTable(f.path, f.type,
                                                         std::vector<int>{0});
                         CHECK_OK(res.status());
                         *rows = res.value()->num_rows();
                         *cols = res.value()->num_columns();
                       })});

    results.push_back({"proj_id / FilterOptions pushdown",
                       Measure([&](int64_t* rows, int* cols) {
                         std::vector<std::string> columns = {"id"};
                         graphar::util::FilterOptions options;
                         options.columns = std::ref(columns);
                         auto res =
                             gfs->ReadFileToTable(f.path, f.type, options);
                         CHECK_OK(res.status());
                         *rows = res.value()->num_rows();
                         *cols = res.value()->num_columns();
                       })});

    results.push_back({"proj_name / FilterOptions pushdown",
                       Measure([&](int64_t* rows, int* cols) {
                         std::vector<std::string> columns = {"name"};
                         graphar::util::FilterOptions options;
                         options.columns = std::ref(columns);
                         auto res =
                             gfs->ReadFileToTable(f.path, f.type, options);
                         CHECK_OK(res.status());
                         *rows = res.value()->num_rows();
                         *cols = res.value()->num_columns();
                       })});

    results.push_back({"filter id>500000 (52%) pushdown",
                       Measure([&](int64_t* rows, int* cols) {
                         graphar::util::FilterOptions options;
                         options.filter = filter_gt_500000;
                         auto res =
                             gfs->ReadFileToTable(f.path, f.type, options);
                         CHECK_OK(res.status());
                         *rows = res.value()->num_rows();
                         *cols = res.value()->num_columns();
                       })});

    results.push_back({"filter id>=999000 (4.7%) pushdown",
                       Measure([&](int64_t* rows, int* cols) {
                         graphar::util::FilterOptions options;
                         options.filter = filter_ge_999000;
                         auto res =
                             gfs->ReadFileToTable(f.path, f.type, options);
                         CHECK_OK(res.status());
                         *rows = res.value()->num_rows();
                         *cols = res.value()->num_columns();
                       })});

    results.push_back({"filter id>=999000 + proj score pushdown",
                       Measure([&](int64_t* rows, int* cols) {
                         std::vector<std::string> columns = {"score"};
                         graphar::util::FilterOptions options;
                         options.filter = filter_ge_999000;
                         options.columns = std::ref(columns);
                         auto res =
                             gfs->ReadFileToTable(f.path, f.type, options);
                         CHECK_OK(res.status());
                         *rows = res.value()->num_rows();
                         *cols = res.value()->num_columns();
                       })});

    results.push_back({"filter id>=999000 old-way (full+memory filter)",
                       Measure([&](int64_t* rows, int* cols) {
                         auto full_res = gfs->ReadFileToTable(f.path, f.type);
                         CHECK_OK(full_res.status());
                         auto filtered =
                             MemoryGreaterEqual(full_res.value(), 999000);
                         *rows = filtered->num_rows();
                         *cols = filtered->num_columns();
                       })});

    // Verify row/column counts for correctness.
    for (auto& cr : results) {
      const auto& name = cr.name;
      const auto& r = cr.result;
      if (name.rfind("full_read", 0) == 0) {
        if (r.rows != n || r.cols != 3) {
          std::fprintf(stderr, "%s: unexpected %" PRId64 " rows/%d cols\n",
                       name.c_str(), r.rows, r.cols);
          return 1;
        }
      } else if (name.find("proj_id") != std::string::npos) {
        if (r.rows != n || r.cols != 1) {
          std::fprintf(stderr, "%s: unexpected %" PRId64 " rows/%d cols\n",
                       name.c_str(), r.rows, r.cols);
          return 1;
        }
      } else if (name.find("proj_name") != std::string::npos) {
        if (r.rows != n || r.cols != 1) {
          std::fprintf(stderr, "%s: unexpected %" PRId64 " rows/%d cols\n",
                       name.c_str(), r.rows, r.cols);
          return 1;
        }
      } else if (name.find("id>500000") != std::string::npos) {
        if (r.rows != rows_gt_500000 || r.cols != 3) {
          std::fprintf(stderr, "%s: unexpected %" PRId64 " rows/%d cols\n",
                       name.c_str(), r.rows, r.cols);
          return 1;
        }
      } else if (name.find("id>=999000 + proj") != std::string::npos) {
        if (r.rows != rows_ge_999000 || r.cols != 1) {
          std::fprintf(stderr, "%s: unexpected %" PRId64 " rows/%d cols\n",
                       name.c_str(), r.rows, r.cols);
          return 1;
        }
      } else if (name.find("id>=999000") != std::string::npos) {
        if (r.rows != rows_ge_999000 || r.cols != 3) {
          std::fprintf(stderr, "%s: unexpected %" PRId64 " rows/%d cols\n",
                       name.c_str(), r.rows, r.cols);
          return 1;
        }
      }
    }
    per_fmt.push_back(std::move(results));
  }

  const auto& p = per_fmt[0];
  const auto& v = per_fmt[1];
  std::printf("%-42s | %-20s | %-20s | %s\n", "case (1M rows x 3 cols)",
              "parquet", "vortex", "vortex vs parquet");
  std::printf("%s\n",
              "-------------------------------------------"
              "+----------------------+----------------------+"
              "-------------------");
  for (size_t i = 0; i < p.size(); ++i) {
    const Result& pr = p[i].result;
    const Result& vr = v[i].result;
    std::printf("%-42s | %7.2f ms %4" PRId64 " r %dc | %7.2f ms %4" PRId64
                " r %dc | %5.2fx\n",
                p[i].name.c_str(), pr.ms, pr.rows, pr.cols, vr.ms, vr.rows,
                vr.cols, pr.ms / vr.ms);
  }

  fs::remove_all(dir);
  return 0;
}
