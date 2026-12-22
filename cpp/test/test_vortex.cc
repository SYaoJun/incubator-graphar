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

#include <cstdlib>
#include <iostream>
#include <string>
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
}

}  // namespace graphar

#endif  // GRAPHAR_VORTEX
