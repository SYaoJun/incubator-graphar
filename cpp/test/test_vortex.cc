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

#ifdef GRAPHAR_VORTEX

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "arrow/api.h"
#include "arrow/filesystem/api.h"

#include <catch2/catch_test_macros.hpp>

#include "./util.h"
#include "graphar/expression.h"
#include "graphar/filesystem.h"
#include "graphar/fwd.h"
#include "graphar/graph_info.h"
#include "graphar/reader_util.h"
#include "graphar/types.h"
#include "graphar/writer_util.h"
#include "vortex/expr.hpp"
#include "vortex/file.hpp"
#include "vortex/scalar.hpp"

namespace graphar {

TEST_CASE("VortexFileFormat") {
  // Create a simple Arrow Table for testing
  auto int_builder = std::make_shared<arrow::Int64Builder>();
  auto str_builder = std::make_shared<arrow::StringBuilder>();
  auto float_builder = std::make_shared<arrow::DoubleBuilder>();

  REQUIRE(int_builder->AppendValues({1, 2, 3, 4, 5}).ok());
  REQUIRE(
      str_builder->AppendValues({"Alice", "Bob", "Carol", "Dave", "Eve"}).ok());
  REQUIRE(float_builder->AppendValues({1.1, 2.2, 3.3, 4.4, 5.5}).ok());

  std::shared_ptr<arrow::Array> int_array, str_array, float_array;
  REQUIRE(int_builder->Finish(&int_array).ok());
  REQUIRE(str_builder->Finish(&str_array).ok());
  REQUIRE(float_builder->Finish(&float_array).ok());

  auto schema = arrow::schema({arrow::field("id", arrow::int64()),
                               arrow::field("name", arrow::utf8()),
                               arrow::field("score", arrow::float64())});
  auto table = arrow::Table::Make(schema, {int_array, str_array, float_array});
  REQUIRE(table->num_rows() == 5);
  REQUIRE(table->num_columns() == 3);

  // Create a local FileSystem
  auto arrow_fs = std::make_shared<arrow::fs::LocalFileSystem>();
  auto fs = std::make_shared<FileSystem>(arrow_fs);

  const std::string vortex_path = "/tmp/graphar_test_vortex/test_table.vortex";
  // Ensure directory exists
  REQUIRE(arrow_fs->CreateDir("/tmp/graphar_test_vortex").ok());

  SECTION("WriteAndReadRoundTrip") {
    // Write table to vortex file
    auto write_options = std::make_shared<WriterOptions>();
    auto status = fs->WriteTableToFile(table, FileType::VORTEX, vortex_path,
                                       write_options);
    REQUIRE(status.ok());

    // Read it back
    std::vector<int> all_columns;
    auto result =
        fs->ReadFileToTable(vortex_path, FileType::VORTEX, all_columns);
    REQUIRE(!result.has_error());
    auto read_table = result.value();

    // Verify schema and data
    REQUIRE(read_table->num_rows() == 5);
    REQUIRE(read_table->num_columns() == 3);
    REQUIRE(read_table->schema()->field(0)->name() == "id");
    REQUIRE(read_table->schema()->field(1)->name() == "name");
    REQUIRE(read_table->schema()->field(2)->name() == "score");

    // Verify column data types (vortex may convert utf8 -> utf8_view)
    REQUIRE(read_table->schema()->field(0)->type()->id() == arrow::Type::INT64);
    REQUIRE(
        (read_table->schema()->field(1)->type()->id() == arrow::Type::STRING ||
         read_table->schema()->field(1)->type()->id() ==
             arrow::Type::STRING_VIEW));
    REQUIRE(read_table->schema()->field(2)->type()->id() ==
            arrow::Type::DOUBLE);

    std::cout << "[VortexRoundTrip] Read back " << read_table->num_rows()
              << " rows, " << read_table->num_columns() << " columns"
              << std::endl;
  }

  SECTION("ReadWithColumnSelection") {
    // Write first
    auto write_options = std::make_shared<WriterOptions>();
    auto status = fs->WriteTableToFile(table, FileType::VORTEX, vortex_path,
                                       write_options);
    REQUIRE(status.ok());

    // Read with column indices: only "id" (0) and "score" (2)
    std::vector<int> column_indices = {0, 2};
    auto result =
        fs->ReadFileToTable(vortex_path, FileType::VORTEX, column_indices);
    REQUIRE(!result.has_error());
    auto read_table = result.value();

    REQUIRE(read_table->num_rows() == 5);
    REQUIRE(read_table->num_columns() == 2);
    REQUIRE(read_table->schema()->field(0)->name() == "id");
    REQUIRE(read_table->schema()->field(1)->name() == "score");

    std::cout << "[VortexColumnSelect] Read back " << read_table->num_rows()
              << " rows, " << read_table->num_columns() << " columns"
              << std::endl;
  }

  SECTION("FileTypeConversion") {
    // Verify FileType string conversion works for vortex
    REQUIRE(std::string(FileTypeToString(FileType::VORTEX)) == "vortex");
    REQUIRE(StringToFileType("vortex") == FileType::VORTEX);
  }

  SECTION("FilterAndProjectionPushdown") {
    auto write_options = std::make_shared<WriterOptions>();
    auto status = fs->WriteTableToFile(table, FileType::VORTEX, vortex_path,
                                       write_options);
    REQUIRE(status.ok());

    auto column_values = [](const std::shared_ptr<arrow::Table>& t, int col) {
      std::vector<std::string> values;
      for (int64_t i = 0; i < t->num_rows(); ++i) {
        auto scalar = t->column(col)->GetScalar(i);
        REQUIRE(scalar.ok());
        values.push_back(scalar.ValueOrDie()->ToString());
      }
      return values;
    };

    // Projection only: select columns by name, preserving the requested order.
    {
      util::FilterOptions options;
      std::vector<std::string> columns = {"name", "id"};
      options.columns = std::ref(columns);
      auto result = fs->ReadFileToTable(vortex_path, FileType::VORTEX, options);
      REQUIRE(!result.has_error());
      auto read_table = result.value();
      REQUIRE(read_table->num_rows() == 5);
      REQUIRE(read_table->num_columns() == 2);
      REQUIRE(read_table->schema()->field(0)->name() == "name");
      REQUIRE(read_table->schema()->field(1)->name() == "id");
      REQUIRE(column_values(read_table, 0) ==
              std::vector<std::string>{"Alice", "Bob", "Carol", "Dave", "Eve"});
      REQUIRE(column_values(read_table, 1) ==
              std::vector<std::string>{"1", "2", "3", "4", "5"});
    }

    // Filter only: int32 literal compared against an int64 column (the
    // literal must be cast to the column dtype).
    {
      util::FilterOptions options;
      options.filter = _GreaterThan(_Property("id"), _Literal(2));
      auto result = fs->ReadFileToTable(vortex_path, FileType::VORTEX, options);
      REQUIRE(!result.has_error());
      auto read_table = result.value();
      REQUIRE(read_table->num_rows() == 3);
      REQUIRE(read_table->num_columns() == 3);
      REQUIRE(column_values(read_table, 0) ==
              std::vector<std::string>{"3", "4", "5"});
    }

    // Filter + projection where the filter column is not projected, using
    // AND / >= / != with int64 and string literals.
    {
      util::FilterOptions options;
      options.filter =
          _And(_GreaterEqual(_Property("id"), _Literal(int64_t{2})),
               _NotEqual(_Property("name"), _Literal("Dave")));
      std::vector<std::string> columns = {"score"};
      options.columns = std::ref(columns);
      auto result = fs->ReadFileToTable(vortex_path, FileType::VORTEX, options);
      REQUIRE(!result.has_error());
      auto read_table = result.value();
      REQUIRE(read_table->num_rows() == 3);
      REQUIRE(read_table->num_columns() == 1);
      REQUIRE(read_table->schema()->field(0)->name() == "score");
      REQUIRE(column_values(read_table, 0) ==
              std::vector<std::string>{"2.2", "3.3", "5.5"});
    }

    // OR / NOT operators with a string equality predicate.
    {
      util::FilterOptions options;
      options.filter =
          _Or(_Equal(_Property("name"), _Literal("Alice")),
              _Not(_LessThan(_Property("id"), _Literal(int64_t{5}))));
      auto result = fs->ReadFileToTable(vortex_path, FileType::VORTEX, options);
      REQUIRE(!result.has_error());
      auto read_table = result.value();
      REQUIRE(read_table->num_rows() == 2);
      REQUIRE(column_values(read_table, 0) ==
              std::vector<std::string>{"1", "5"});
    }

    // Filter with no matching rows returns an empty table with full schema.
    {
      util::FilterOptions options;
      options.filter = _GreaterThan(_Property("id"), _Literal(int64_t{100}));
      auto result = fs->ReadFileToTable(vortex_path, FileType::VORTEX, options);
      REQUIRE(!result.has_error());
      auto read_table = result.value();
      REQUIRE(read_table->num_rows() == 0);
      REQUIRE(read_table->num_columns() == 3);
      REQUIRE(read_table->schema()->field_names() ==
              std::vector<std::string>{"id", "name", "score"});
    }

    // Unknown filter column returns an error status instead of throwing.
    {
      util::FilterOptions options;
      options.filter = _Equal(_Property("missing"), _Literal(1));
      auto result = fs->ReadFileToTable(vortex_path, FileType::VORTEX, options);
      REQUIRE(result.has_error());
    }
  }

  SECTION("WriterOptions") {
    auto find_stat = [](const std::vector<FileStatistic>& stats,
                        const std::string& column,
                        const std::string& name) -> const FileStatistic* {
      for (const auto& stat : stats) {
        if (stat.column == column && stat.stat == name) {
          return &stat;
        }
      }
      return nullptr;
    };
    auto check_round_trip = [&](const std::string& path,
                                const std::shared_ptr<WriterOptions>& options) {
      auto status =
          fs->WriteTableToFile(table, FileType::VORTEX, path, options);
      REQUIRE(status.ok());
      auto count = fs->GetFileRowCount(path, FileType::VORTEX);
      REQUIRE(!count.has_error());
      REQUIRE(count.value() == 5);
      auto read = fs->ReadFileToTable(path, FileType::VORTEX);
      REQUIRE(!read.has_error());
      REQUIRE(read.value()->num_rows() == 5);
      for (int i = 0; i < table->num_columns(); ++i) {
        REQUIRE(read.value()->column(i)->ToString() ==
                table->column(i)->ToString());
      }
    };

    // Every compressor mode produces a readable file with footer stats.
    std::vector<std::pair<std::string, WriterOptions::VortexCompressor>>
        compressors = {
            {"default", WriterOptions::VortexCompressor::default_compressor},
            {"btrblocks", WriterOptions::VortexCompressor::btrblocks},
            {"btrblocks_nodict", WriterOptions::VortexCompressor::btrblocks},
            {"compact", WriterOptions::VortexCompressor::compact},
            {"uncompressed", WriterOptions::VortexCompressor::uncompressed},
        };
    for (const auto& entry : compressors) {
      INFO("compressor case: " << entry.first);
      auto builder =
          WriterOptions::VortexOptionBuilder().compressor(entry.second);
      if (entry.first == "btrblocks_nodict") {
        builder.exclude_int_dict_encoding(true);
      } else if (entry.first == "compact") {
        builder.pco_level(4)
            .zstd_level(1)
            .zstd_use_dicts(false)
            .zstd_values_per_page(4096);
      }
      auto options = builder.row_block_size(1024).build();
      const std::string path = vortex_path + "." + entry.first;
      check_round_trip(path, options);

      auto stats = fs->GetFileStatistics(path, FileType::VORTEX);
      REQUIRE(!stats.has_error());
      const auto* min_id = find_stat(stats.value(), "id", "min");
      REQUIRE(min_id != nullptr);
      REQUIRE(min_id->value == "1");
      REQUIRE(min_id->exact);
      const auto* max_id = find_stat(stats.value(), "id", "max");
      REQUIRE(max_id != nullptr);
      REQUIRE(max_id->value == "5");
      const auto* null_id = find_stat(stats.value(), "id", "null_count");
      REQUIRE(null_id != nullptr);
      REQUIRE(null_id->value == "0");
      const auto* min_name = find_stat(stats.value(), "name", "min");
      REQUIRE(min_name != nullptr);
      REQUIRE(min_name->value == "Alice");
      const auto* max_name = find_stat(stats.value(), "name", "max");
      REQUIRE(max_name != nullptr);
      REQUIRE(max_name->value == "Eve");

      auto inspect = fs->InspectFile(path, FileType::VORTEX);
      REQUIRE(!inspect.has_error());
      const std::string& text = inspect.value();
      REQUIRE(text.find("RowCount: 5") != std::string::npos);
      REQUIRE(text.find("DType:") != std::string::npos);
      REQUIRE(text.find("id:") != std::string::npos);
      REQUIRE(text.find("min = 1") != std::string::npos);
      REQUIRE(text.find("max = 5") != std::string::npos);
    }

    // Per-column compressor override, row block size and max variable length
    // statistics size.
    {
      auto options =
          WriterOptions::VortexOptionBuilder()
              .compressor(WriterOptions::VortexCompressor::default_compressor)
              .column_compressor("id",
                                 WriterOptions::VortexCompressor::uncompressed)
              .column_compressor("name",
                                 WriterOptions::VortexCompressor::compact)
              .row_block_size(2048)
              .max_variable_length_statistics_size(128)
              .build();
      REQUIRE(options->getVortexOption()->column_compressor.size() == 2);
      check_round_trip(vortex_path + ".column_options", options);
    }

    // Custom statistics selection: only requested stats appear in the footer.
    {
      auto options = WriterOptions::VortexOptionBuilder()
                         .file_statistics({"min", "max"})
                         .build();
      const std::string path = vortex_path + ".custom_stats";
      check_round_trip(path, options);
      auto stats = fs->GetFileStatistics(path, FileType::VORTEX);
      REQUIRE(!stats.has_error());
      REQUIRE(find_stat(stats.value(), "id", "min") != nullptr);
      REQUIRE(find_stat(stats.value(), "id", "max") != nullptr);
      REQUIRE(find_stat(stats.value(), "id", "null_count") == nullptr);
    }

    // Disable statistics entirely.
    {
      auto options =
          WriterOptions::VortexOptionBuilder().enable_statistics(false).build();
      const std::string path = vortex_path + ".no_stats";
      check_round_trip(path, options);
      auto stats = fs->GetFileStatistics(path, FileType::VORTEX);
      REQUIRE(!stats.has_error());
      REQUIRE(stats.value().empty());
      auto inspect = fs->InspectFile(path, FileType::VORTEX);
      REQUIRE(!inspect.has_error());
      REQUIRE(inspect.value().find("Statistics: <none>") != std::string::npos);
    }

    // Invalid option values are reported as errors instead of aborting.
    {
      auto zero_block =
          WriterOptions::VortexOptionBuilder().row_block_size(0).build();
      auto status = fs->WriteTableToFile(
          table, FileType::VORTEX, vortex_path + ".bad_block", zero_block);
      REQUIRE(!status.ok());

      auto unknown_stat = WriterOptions::VortexOptionBuilder()
                              .file_statistics({"bogus"})
                              .build();
      status = fs->WriteTableToFile(table, FileType::VORTEX,
                                    vortex_path + ".bad_stat", unknown_stat);
      REQUIRE(!status.ok());

      auto unknown_column =
          WriterOptions::VortexOptionBuilder()
              .column_compressor("missing",
                                 WriterOptions::VortexCompressor::uncompressed)
              .build();
      status = fs->WriteTableToFile(
          table, FileType::VORTEX, vortex_path + ".bad_column", unknown_column);
      REQUIRE(!status.ok());
    }

    // exclude_dtype omits the DType from the footer; the file can be written
    // but cannot be reopened by GraphAr without an out-of-band dtype.
    {
      auto options =
          WriterOptions::VortexOptionBuilder().exclude_dtype(true).build();
      const std::string path = vortex_path + ".no_dtype";
      auto status =
          fs->WriteTableToFile(table, FileType::VORTEX, path, options);
      REQUIRE(status.ok());
      auto read = fs->ReadFileToTable(path, FileType::VORTEX);
      REQUIRE(read.has_error());
    }

    // Parquet row count and inspect interop.
    {
      const std::string parquet_path = vortex_path + ".parquet";
      auto status = fs->WriteTableToFile(table, FileType::PARQUET, parquet_path,
                                         std::make_shared<WriterOptions>());
      REQUIRE(status.ok());
      auto count = fs->GetFileRowCount(parquet_path, FileType::PARQUET);
      REQUIRE(!count.has_error());
      REQUIRE(count.value() == 5);
      auto inspect = fs->InspectFile(parquet_path, FileType::PARQUET);
      REQUIRE(!inspect.has_error());
      REQUIRE(inspect.value().find("RowCount: 5") != std::string::npos);
      REQUIRE(inspect.value().find("Schema:") != std::string::npos);
      REQUIRE(inspect.value().find("id: int64") != std::string::npos);
      // Non-vortex formats have no footer statistics.
      auto stats = fs->GetFileStatistics(parquet_path, FileType::PARQUET);
      REQUIRE(!stats.has_error());
      REQUIRE(stats.value().empty());
    }

    // Missing files and unsupported formats return errors.
    {
      const std::string missing = "/tmp/graphar_test_vortex/missing.vortex";
      REQUIRE(fs->GetFileRowCount(missing, FileType::VORTEX).has_error());
      REQUIRE(fs->GetFileStatistics(missing, FileType::VORTEX).has_error());
      REQUIRE(fs->InspectFile(missing, FileType::VORTEX).has_error());
      REQUIRE(fs->GetFileRowCount(vortex_path, FileType::CSV).has_error());
    }
  }

  // Cleanup
  REQUIRE(arrow_fs->DeleteDir("/tmp/graphar_test_vortex").ok());
}

TEST_CASE_METHOD(GlobalFixture, "VortexLdbcSample") {
  const std::string vortex_root = test_data_dir + "/ldbc_sample/vortex";
  const std::string parquet_root = test_data_dir + "/ldbc_sample/parquet";

  SECTION("GraphInfo") {
    auto maybe_graph_info =
        GraphInfo::Load(vortex_root + "/ldbc_sample.graph.yml");
    REQUIRE(maybe_graph_info.status().ok());
    auto graph_info = maybe_graph_info.value();
    REQUIRE(graph_info->GetName() == "ldbc_sample");

    auto vertex_info = graph_info->GetVertexInfo("person");
    REQUIRE(vertex_info != nullptr);
    REQUIRE(vertex_info->GetChunkSize() == 100);
    REQUIRE(vertex_info->GetPropertyGroups().size() == 2);
    for (const auto& group : vertex_info->GetPropertyGroups()) {
      REQUIRE(group->GetFileType() == FileType::VORTEX);
    }

    auto edge_info = graph_info->GetEdgeInfo("person", "knows", "person");
    REQUIRE(edge_info != nullptr);
    REQUIRE(edge_info->GetChunkSize() == 1024);
    for (auto adj_list_type :
         {AdjListType::unordered_by_source, AdjListType::ordered_by_source,
          AdjListType::ordered_by_dest}) {
      auto adj_list = edge_info->GetAdjacentList(adj_list_type);
      REQUIRE(adj_list != nullptr);
      REQUIRE(adj_list->GetFileType() == FileType::VORTEX);
    }
    for (const auto& group : edge_info->GetPropertyGroups()) {
      REQUIRE(group->GetFileType() == FileType::VORTEX);
    }
  }

  SECTION("ReadChunks") {
    auto arrow_fs = std::make_shared<arrow::fs::LocalFileSystem>();
    auto fs = std::make_shared<FileSystem>(arrow_fs);
    auto read_table = [&](const std::string& root, FileType file_type,
                          const std::string& rel_path) {
      auto result = fs->ReadFileToTable(root + "/" + rel_path, file_type);
      INFO(root + "/" + rel_path
           << ": " << (result.has_error() ? result.status().message() : ""));
      REQUIRE(!result.has_error());
      return result.value();
    };

    SECTION("VertexPropertyGroups") {
      // id property group (int64)
      auto table =
          read_table(vortex_root, FileType::VORTEX, "vertex/person/id/chunk0");
      REQUIRE(table->num_rows() == 100);
      REQUIRE(table->num_columns() == 2);
      REQUIRE(table->schema()->field(0)->name() == "_graphArVertexIndex");
      REQUIRE(table->schema()->field(1)->name() == "id");

      // string property group: vortex reads utf8 columns back as utf8_view,
      // so only verify shape and column names
      table = read_table(vortex_root, FileType::VORTEX,
                         "vertex/person/firstName_lastName_gender/chunk0");
      REQUIRE(table->num_rows() == 100);
      REQUIRE(table->num_columns() == 4);
      REQUIRE(table->schema()->field(1)->name() == "firstName");
      REQUIRE(table->schema()->field(2)->name() == "lastName");
      REQUIRE(table->schema()->field(3)->name() == "gender");
      auto string_type_id = table->schema()->field(1)->type()->id();
      REQUIRE((string_type_id == arrow::Type::STRING ||
               string_type_id == arrow::Type::STRING_VIEW));

      // list<float> property group
      table = read_table(vortex_root, FileType::VORTEX,
                         "vertex/person/feature/chunk0");
      REQUIRE(table->num_rows() == 100);
      REQUIRE(table->num_columns() == 2);
      REQUIRE(table->schema()->field(1)->type()->id() == arrow::Type::LIST);
    }

    SECTION("EdgeChunks") {
      auto table = read_table(
          vortex_root, FileType::VORTEX,
          "edge/person_knows_person/ordered_by_source/creationDate/part0/"
          "chunk0");
      REQUIRE(table->num_rows() == 667);
      REQUIRE(table->num_columns() == 1);
      REQUIRE(table->schema()->field(0)->name() == "creationDate");

      table = read_table(
          vortex_root, FileType::VORTEX,
          "edge/person_knows_person/ordered_by_source/creationDate-date/"
          "part0/chunk0");
      REQUIRE(table->num_rows() == 667);
      REQUIRE(table->schema()->field(0)->type()->id() == arrow::Type::DATE32);

      table = read_table(
          vortex_root, FileType::VORTEX,
          "edge/person_knows_person/ordered_by_source/creationDate-timestamp/"
          "part0/chunk0");
      REQUIRE(table->num_rows() == 667);
      REQUIRE(table->schema()->field(0)->type()->id() ==
              arrow::Type::TIMESTAMP);
    }

    SECTION("MatchesParquetData") {
      const std::vector<std::string> rel_paths = {
          "vertex/person/id/chunk0",
          "vertex/person/feature/chunk3",
          "edge/person_knows_person/ordered_by_source/adj_list/part0/chunk0",
          "edge/person_knows_person/ordered_by_dest/adj_list/part0/chunk0",
          "edge/person_knows_person/ordered_by_source/adj_list/part2/chunk1",
          "edge/person_knows_person/unordered_by_source/adj_list/part0/chunk0",
          "edge/person_knows_person/ordered_by_source/creationDate-date/part0/"
          "chunk0",
          "edge/person_knows_person/ordered_by_source/creationDate-timestamp/"
          "part0/chunk0",
      };
      for (const auto& rel_path : rel_paths) {
        auto vortex_table = read_table(vortex_root, FileType::VORTEX, rel_path);
        auto parquet_table =
            read_table(parquet_root, FileType::PARQUET, rel_path);
        REQUIRE(vortex_table->num_rows() == parquet_table->num_rows());
        REQUIRE(vortex_table->num_columns() == parquet_table->num_columns());
        REQUIRE(vortex_table->schema()->field_names() ==
                parquet_table->schema()->field_names());
        for (int i = 0; i < parquet_table->num_columns(); ++i) {
          REQUIRE(vortex_table->column(i)->ToString() ==
                  parquet_table->column(i)->ToString());
        }
      }
    }
  }

  SECTION("ChunkMetadata") {
    auto arrow_fs = std::make_shared<arrow::fs::LocalFileSystem>();
    auto fs = std::make_shared<FileSystem>(arrow_fs);
    auto read_count = [&](const std::string& path) -> int64_t {
      auto maybe = fs->ReadFileToValue<IdType>(path);
      REQUIRE(!maybe.has_error());
      return static_cast<int64_t>(maybe.value());
    };
    auto find_stat_value =
        [](const std::vector<FileStatistic>& stats, const std::string& column,
           const std::string& name, std::string* value) -> bool {
      for (const auto& stat : stats) {
        if (stat.column == column && stat.stat == name) {
          *value = stat.value;
          return true;
        }
      }
      return false;
    };
    auto check_int64_stats = [&](const std::string& path) {
      auto maybe_table = fs->ReadFileToTable(path, FileType::VORTEX);
      REQUIRE(!maybe_table.has_error());
      auto table = maybe_table.value();
      auto maybe_stats = fs->GetFileStatistics(path, FileType::VORTEX);
      REQUIRE(!maybe_stats.has_error());
      const auto& stats = maybe_stats.value();
      for (int c = 0; c < table->num_columns(); ++c) {
        const auto& field = table->schema()->field(c);
        REQUIRE(field->type()->id() == arrow::Type::INT64);
        auto array = std::static_pointer_cast<arrow::Int64Array>(
            table->column(c)->chunk(0));
        int64_t min_v = std::numeric_limits<int64_t>::max();
        int64_t max_v = std::numeric_limits<int64_t>::min();
        int64_t nulls = 0;
        for (int64_t r = 0; r < array->length(); ++r) {
          if (array->IsNull(r)) {
            ++nulls;
          } else {
            min_v = std::min(min_v, array->Value(r));
            max_v = std::max(max_v, array->Value(r));
          }
        }
        std::string value;
        REQUIRE(find_stat_value(stats, field->name(), "min", &value));
        REQUIRE(value == std::to_string(min_v));
        REQUIRE(find_stat_value(stats, field->name(), "max", &value));
        REQUIRE(value == std::to_string(max_v));
        REQUIRE(find_stat_value(stats, field->name(), "null_count", &value));
        REQUIRE(value == std::to_string(nulls));
      }
    };

    // Vertex chunk row counts from the footer sum up to vertex_count.
    const int64_t vertex_count =
        read_count(vortex_root + "/vertex/person/vertex_count");
    REQUIRE(vertex_count == 903);
    int64_t vertex_rows = 0;
    for (int i = 0; i < 10; ++i) {
      const std::string rel = "vertex/person/id/chunk" + std::to_string(i);
      const std::string path = vortex_root + "/" + rel;
      auto count = fs->GetFileRowCount(path, FileType::VORTEX);
      REQUIRE(!count.has_error());
      auto table = fs->ReadFileToTable(path, FileType::VORTEX);
      REQUIRE(!table.has_error());
      REQUIRE(count.value() == table.value()->num_rows());
      auto pq_count =
          fs->GetFileRowCount(parquet_root + "/" + rel, FileType::PARQUET);
      REQUIRE(!pq_count.has_error());
      REQUIRE(count.value() == pq_count.value());
      auto pq_table =
          fs->ReadFileToTable(parquet_root + "/" + rel, FileType::PARQUET);
      REQUIRE(!pq_table.has_error());
      REQUIRE(count.value() == pq_table.value()->num_rows());
      vertex_rows += count.value();
      check_int64_stats(path);
    }
    REQUIRE(vertex_rows == vertex_count);

    // Edge adj-list chunk row counts sum up to the GraphAr edge_count files.
    const std::string ordered_root =
        vortex_root + "/edge/person_knows_person/ordered_by_source";
    for (int i = 0; i < 10; ++i) {
      const int64_t expected =
          read_count(ordered_root + "/edge_count" + std::to_string(i));
      int64_t part_rows = 0;
      for (int j = 0;; ++j) {
        const std::string rel =
            "edge/person_knows_person/ordered_by_source/adj_list/part" +
            std::to_string(i) + "/chunk" + std::to_string(j);
        const std::string path = vortex_root + "/" + rel;
        auto count = fs->GetFileRowCount(path, FileType::VORTEX);
        if (count.has_error()) {
          REQUIRE(j > 0);
          break;
        }
        auto table = fs->ReadFileToTable(path, FileType::VORTEX);
        REQUIRE(!table.has_error());
        REQUIRE(count.value() == table.value()->num_rows());
        auto pq_count =
            fs->GetFileRowCount(parquet_root + "/" + rel, FileType::PARQUET);
        REQUIRE(!pq_count.has_error());
        REQUIRE(pq_count.value() == count.value());
        part_rows += count.value();
      }
      REQUIRE(part_rows == expected);
    }

    // Footer statistics also align with Arrow data on an edge adj-list chunk.
    check_int64_stats(vortex_root +
                      "/edge/person_knows_person/ordered_by_source/adj_list/"
                      "part0/chunk0");

    // String column footer stats are present with default settings.
    {
      const std::string path =
          vortex_root + "/vertex/person/firstName_lastName_gender/chunk0";
      auto maybe_stats = fs->GetFileStatistics(path, FileType::VORTEX);
      REQUIRE(!maybe_stats.has_error());
      std::string value;
      REQUIRE(find_stat_value(maybe_stats.value(), "firstName", "min", &value));
      REQUIRE(!value.empty());
      REQUIRE(find_stat_value(maybe_stats.value(), "firstName", "max", &value));
      REQUIRE(!value.empty());
      REQUIRE(find_stat_value(maybe_stats.value(), "firstName", "null_count",
                              &value));
      REQUIRE(value == "0");
    }

    // InspectFile summarizes a chunk like `vortex-tui inspect`.
    {
      const std::string path = vortex_root + "/vertex/person/id/chunk0";
      auto inspect = fs->InspectFile(path, FileType::VORTEX);
      REQUIRE(!inspect.has_error());
      const std::string& text = inspect.value();
      REQUIRE(text.find("RowCount: 100") != std::string::npos);
      REQUIRE(text.find("DType:") != std::string::npos);
      REQUIRE(text.find("_graphArVertexIndex:") != std::string::npos);
      REQUIRE(text.find("id:") != std::string::npos);
      REQUIRE(text.find("min = ") != std::string::npos);
      REQUIRE(text.find("max = ") != std::string::npos);
    }

    // Footer statistics drive file-level pruning of non-overlapping filters.
    {
      const std::string path = vortex_root + "/vertex/person/id/chunk0";
      auto vfile = vortex::VortexFile::Open(path);
      REQUIRE(vfile.RowCount() == 100);
      auto maybe_stats = fs->GetFileStatistics(path, FileType::VORTEX);
      REQUIRE(!maybe_stats.has_error());
      std::string min_id, max_id;
      REQUIRE(find_stat_value(maybe_stats.value(), "id", "min", &min_id));
      REQUIRE(find_stat_value(maybe_stats.value(), "id", "max", &max_id));
      const int64_t min_v = std::stoll(min_id);
      const int64_t max_v = std::stoll(max_id);
      using vortex::expr::column;
      using vortex::expr::gt;
      using vortex::expr::literal;
      using vortex::expr::lt;
      auto beyond_max =
          gt(column("id"), literal(vortex::scalar::int64(max_v + 1)));
      REQUIRE(vfile.CanPrune(beyond_max));
      auto below_min =
          lt(column("id"), literal(vortex::scalar::int64(min_v - 1)));
      REQUIRE(vfile.CanPrune(below_min));
      auto overlapping =
          gt(column("id"), literal(vortex::scalar::int64(min_v)));
      REQUIRE_FALSE(vfile.CanPrune(overlapping));
    }
  }
}

}  // namespace graphar

#endif  // GRAPHAR_VORTEX
