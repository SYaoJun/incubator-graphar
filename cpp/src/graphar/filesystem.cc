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

#include <algorithm>
#include <iostream>
#include <memory>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>
#include "graphar/writer_util.h"
#ifdef ARROW_ORC
#include "arrow/adapters/orc/adapter.h"
#endif
#ifdef GRAPHAR_VORTEX
#include "arrow/c/bridge.h"
#include "vortex/dtype.hpp"
#include "vortex/expr.hpp"
#include "vortex/file.hpp"
#include "vortex/scalar.hpp"
#include "vortex/scan.hpp"
#include "vortex/write_options.hpp"
#endif
#include <arrow/compute/api.h>
#include "arrow/api.h"
#include "arrow/csv/api.h"
#include "arrow/dataset/api.h"
#include "parquet/arrow/reader.h"
#if defined(ARROW_VERSION) && ARROW_VERSION <= 12000000
#include "arrow/dataset/file_json.h"
#endif
#include "arrow/filesystem/api.h"
#include "arrow/filesystem/s3fs.h"
#include "arrow/ipc/writer.h"
#include "parquet/arrow/writer.h"
#include "simple-uri-parser/uri_parser.h"

#include "graphar/expression.h"
#include "graphar/filesystem.h"
#include "graphar/fwd.h"
#include "graphar/general_params.h"

namespace graphar::detail {
template <typename U, typename T>
static Status CastToLargeOffsetArray(
    const std::shared_ptr<arrow::Array>& in,
    const std::shared_ptr<arrow::DataType>& to_type,
    std::shared_ptr<arrow::Array>& out) {  // NOLINT(runtime/references)
  auto array_data = in->data()->Copy();
  auto offset = array_data->buffers[1];
  using from_offset_type = typename U::offset_type;
  using to_string_offset_type = typename T::offset_type;
  auto raw_value_offsets_ =
      offset == NULLPTR
          ? NULLPTR
          : reinterpret_cast<const from_offset_type*>(offset->data());
  std::vector<to_string_offset_type> to_offset(offset->size() /
                                               sizeof(from_offset_type));
  for (size_t i = 0; i < to_offset.size(); ++i) {
    to_offset[i] = raw_value_offsets_[i];
  }
  std::shared_ptr<arrow::Buffer> buffer;
  arrow::TypedBufferBuilder<to_string_offset_type> buffer_builder;
  RETURN_NOT_ARROW_OK(
      buffer_builder.Append(to_offset.data(), to_offset.size()));
  RETURN_NOT_ARROW_OK(buffer_builder.Finish(&buffer));
  array_data->type = to_type;
  array_data->buffers[1] = buffer;
  out = arrow::MakeArray(array_data);
  RETURN_NOT_ARROW_OK(out->ValidateFull());
  return Status::OK();
}

template <typename U, typename T>
static Status CastToLargeOffsetArray(
    const std::shared_ptr<arrow::ChunkedArray>& in,
    const std::shared_ptr<arrow::DataType>& to_type,
    std::shared_ptr<arrow::ChunkedArray>& out) {  // NOLINT(runtime/references)
  std::vector<std::shared_ptr<arrow::Array>> chunks;
  for (auto const& chunk : in->chunks()) {
    std::shared_ptr<arrow::Array> array;
    auto status = CastToLargeOffsetArray<U, T>(chunk, to_type, array);
    GAR_RETURN_NOT_OK(status);
    chunks.emplace_back(array);
  }
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(out, arrow::ChunkedArray::Make(chunks));
  return Status::OK();
}
}  // namespace graphar::detail

#ifdef GRAPHAR_VORTEX
namespace graphar::detail {
namespace {

// Fetch the Arrow schema of a Vortex file without reading any data. The schema
// is needed to cast filter literals to the column dtypes Vortex expects.
Result<std::shared_ptr<arrow::Schema>> GetVortexFileSchema(
    const vortex::VortexFile& vortex_file) {
  auto c_stream = vortex_file.CreateScanBuilder().IntoStream();
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(
      auto batch_reader, arrow::ImportRecordBatchReader(&c_stream));
  return batch_reader->schema();
}

Result<vortex::scalar::Scalar> ToVortexScalar(const arrow::Scalar& scalar) {
  if (!scalar.is_valid) {
    return Status::Invalid("Vortex filter does not support null literals");
  }
  switch (scalar.type->id()) {
  case arrow::Type::BOOL:
    return vortex::scalar::bool_(
        static_cast<const arrow::BooleanScalar&>(scalar).value);
  case arrow::Type::INT8:
    return vortex::scalar::int8(
        static_cast<const arrow::Int8Scalar&>(scalar).value);
  case arrow::Type::INT16:
    return vortex::scalar::int16(
        static_cast<const arrow::Int16Scalar&>(scalar).value);
  case arrow::Type::INT32:
    return vortex::scalar::int32(
        static_cast<const arrow::Int32Scalar&>(scalar).value);
  case arrow::Type::INT64:
    return vortex::scalar::int64(
        static_cast<const arrow::Int64Scalar&>(scalar).value);
  case arrow::Type::UINT8:
    return vortex::scalar::uint8(
        static_cast<const arrow::UInt8Scalar&>(scalar).value);
  case arrow::Type::UINT16:
    return vortex::scalar::uint16(
        static_cast<const arrow::UInt16Scalar&>(scalar).value);
  case arrow::Type::UINT32:
    return vortex::scalar::uint32(
        static_cast<const arrow::UInt32Scalar&>(scalar).value);
  case arrow::Type::UINT64:
    return vortex::scalar::uint64(
        static_cast<const arrow::UInt64Scalar&>(scalar).value);
  case arrow::Type::FLOAT:
    return vortex::scalar::float32(
        static_cast<const arrow::FloatScalar&>(scalar).value);
  case arrow::Type::DOUBLE:
    return vortex::scalar::float64(
        static_cast<const arrow::DoubleScalar&>(scalar).value);
  case arrow::Type::STRING:
  case arrow::Type::LARGE_STRING:
  case arrow::Type::STRING_VIEW:
    return vortex::scalar::string(
        static_cast<const arrow::BaseBinaryScalar&>(scalar).view());
  case arrow::Type::BINARY:
  case arrow::Type::LARGE_BINARY:
  case arrow::Type::BINARY_VIEW: {
    auto view = static_cast<const arrow::BaseBinaryScalar&>(scalar).view();
    return vortex::scalar::binary(reinterpret_cast<const uint8_t*>(view.data()),
                                  view.size());
  }
  default:
    return Status::Invalid("Vortex filter does not support literal type ",
                           scalar.type->ToString());
  }
}

Result<vortex::dtype::DType> ToVortexDType(const arrow::Field& field) {
  ArrowSchema c_schema = {};
  RETURN_NOT_ARROW_OK(arrow::ExportField(field, &c_schema));
  try {
    return vortex::dtype::from_arrow(c_schema);
  } catch (const std::exception& e) {
    return Status::Invalid("Vortex filter does not support column ",
                           field.name(), " of type ", field.type()->ToString(),
                           ": ", e.what());
  }
}

Result<vortex::expr::Expr> ToVortexLiteral(const arrow::Scalar& scalar,
                                           const arrow::Field* target) {
  GAR_ASSIGN_OR_RAISE(auto value, ToVortexScalar(scalar));
  if (target != nullptr) {
    GAR_ASSIGN_OR_RAISE(auto dtype, ToVortexDType(*target));
    try {
      value = vortex::scalar::cast(std::move(value), std::move(dtype));
    } catch (const std::exception& e) {
      return Status::Invalid("Vortex filter cannot cast literal to column ",
                             target->name(), ": ", e.what());
    }
  }
  return vortex::expr::literal(std::move(value));
}

Result<const arrow::Field*> ResolveVortexFilterField(
    const arrow::Schema& schema, const arrow::compute::Expression& expr) {
  const arrow::FieldRef* ref = expr.field_ref();
  if (ref == nullptr || !ref->IsName()) {
    return Status::Invalid(
        "Vortex filter only supports column references by name");
  }
  int index = schema.GetFieldIndex(*ref->name());
  if (index < 0) {
    return Status::Invalid("Vortex filter column ", *ref->name(),
                           " not found in file");
  }
  return schema.field(index).get();
}

Result<vortex::expr::Expr> ToVortexExpr(
    const arrow::compute::Expression& expr, const arrow::Schema& schema,
    const arrow::Field* literal_target = nullptr) {
  if (expr.field_ref() != nullptr) {
    GAR_ASSIGN_OR_RAISE(auto field, ResolveVortexFilterField(schema, expr));
    return vortex::expr::column(field->name());
  }
  if (const arrow::Datum* literal = expr.literal()) {
    if (!literal->is_scalar()) {
      return Status::Invalid("Vortex filter: unsupported literal");
    }
    return ToVortexLiteral(*literal->scalar(), literal_target);
  }
  const arrow::compute::Expression::Call* call = expr.call();
  if (call == nullptr) {
    return Status::Invalid("Vortex filter: unsupported expression ",
                           expr.ToString());
  }
  const std::string& fn = call->function_name;
  const std::vector<arrow::compute::Expression>& args = call->arguments;
  if (fn == "invert" || fn == "not") {
    if (args.size() != 1) {
      return Status::Invalid("Vortex filter: unexpected arguments for ", fn);
    }
    GAR_ASSIGN_OR_RAISE(auto child, ToVortexExpr(args[0], schema));
    return vortex::expr::not_(std::move(child));
  }
  if (args.size() != 2) {
    return Status::Invalid("Vortex filter: unsupported function ", fn);
  }
  const arrow::Field* lhs_target = nullptr;
  const arrow::Field* rhs_target = nullptr;
  const bool is_comparison = fn == "equal" || fn == "not_equal" ||
                             fn == "greater" || fn == "greater_equal" ||
                             fn == "less" || fn == "less_equal";
  if (is_comparison) {
    // Vortex does not implicitly cast comparison operands, so cast a literal
    // operand to the dtype of the column it is compared against.
    if (args[0].field_ref() != nullptr && args[1].literal() != nullptr) {
      GAR_ASSIGN_OR_RAISE(rhs_target,
                          ResolveVortexFilterField(schema, args[0]));
    } else if (args[1].field_ref() != nullptr && args[0].literal() != nullptr) {
      GAR_ASSIGN_OR_RAISE(lhs_target,
                          ResolveVortexFilterField(schema, args[1]));
    }
  }
  GAR_ASSIGN_OR_RAISE(auto lhs, ToVortexExpr(args[0], schema, lhs_target));
  GAR_ASSIGN_OR_RAISE(auto rhs, ToVortexExpr(args[1], schema, rhs_target));
  if (fn == "equal") {
    return vortex::expr::eq(std::move(lhs), std::move(rhs));
  }
  if (fn == "not_equal") {
    return vortex::expr::not_eq_(std::move(lhs), std::move(rhs));
  }
  if (fn == "greater") {
    return vortex::expr::gt(std::move(lhs), std::move(rhs));
  }
  if (fn == "greater_equal") {
    return vortex::expr::gt_eq(std::move(lhs), std::move(rhs));
  }
  if (fn == "less") {
    return vortex::expr::lt(std::move(lhs), std::move(rhs));
  }
  if (fn == "less_equal") {
    return vortex::expr::lt_eq(std::move(lhs), std::move(rhs));
  }
  if (fn == "and_kleene" || fn == "and") {
    return vortex::expr::and_(std::move(lhs), std::move(rhs));
  }
  if (fn == "or_kleene" || fn == "or") {
    return vortex::expr::or_(std::move(lhs), std::move(rhs));
  }
  return Status::Invalid("Vortex filter: unsupported function ", fn);
}

vortex::CompressorKind ToVortexCompressor(
    WriterOptions::VortexCompressor compressor) {
  switch (compressor) {
  case WriterOptions::VortexCompressor::default_compressor:
    return vortex::CompressorKind::Default;
  case WriterOptions::VortexCompressor::btrblocks:
    return vortex::CompressorKind::BtrBlocks;
  case WriterOptions::VortexCompressor::compact:
    return vortex::CompressorKind::Compact;
  case WriterOptions::VortexCompressor::uncompressed:
    return vortex::CompressorKind::Uncompressed;
  }
  return vortex::CompressorKind::Default;
}

void ApplyVortexWriteOptions(const WriterOptions& options,
                             vortex::VortexWriteOptions* write_options) {
  auto vortex_option = options.getVortexOption();
  write_options->SetCompressor(ToVortexCompressor(vortex_option->compressor));
  write_options->SetExcludeIntDictEncoding(
      vortex_option->exclude_int_dict_encoding);
  write_options->SetCompactPcoLevel(vortex_option->pco_level);
  write_options->SetCompactZstdLevel(vortex_option->zstd_level);
  write_options->SetCompactZstdUseDicts(vortex_option->zstd_use_dicts);
  write_options->SetCompactZstdValuesPerPage(
      vortex_option->zstd_values_per_page);
  write_options->SetRowBlockSize(vortex_option->row_block_size);
  write_options->SetMaxVariableLengthStatisticsSize(
      vortex_option->max_variable_length_statistics_size);
  write_options->SetExcludeDType(vortex_option->exclude_dtype);
  if (!vortex_option->enable_statistics) {
    write_options->DisableFileStatistics();
  } else if (!vortex_option->file_statistics.empty()) {
    write_options->SetFileStatistics(vortex_option->file_statistics);
  }
  for (const auto& kv : vortex_option->column_compressor) {
    write_options->SetFieldCompressor(kv.first, ToVortexCompressor(kv.second));
  }
}

}  // namespace
}  // namespace graphar::detail
#endif

namespace graphar {
namespace ds = arrow::dataset;

std::shared_ptr<ds::FileFormat> FileSystem::GetFileFormat(
    const FileType type) const {
  switch (type) {
  case FileType::CSV:
    return std::make_shared<ds::CsvFileFormat>();
  case FileType::PARQUET:
    return std::make_shared<ds::ParquetFileFormat>();
  case FileType::JSON:
    return std::make_shared<ds::JsonFileFormat>();
#ifdef ARROW_ORC
  case FileType::ORC:
    return std::make_shared<ds::OrcFileFormat>();
#endif
  // VORTEX does not use Arrow Dataset FileFormat, handled separately
  default:
    return nullptr;
  }
}

Result<std::shared_ptr<arrow::Table>> FileSystem::ReadFileToTable(
    const std::string& path, FileType file_type,
    const std::vector<int>& column_indices) const noexcept {
#ifdef GRAPHAR_VORTEX
  if (file_type == FileType::VORTEX) {
    // Read via vortex-cxx: open file, scan all data, convert to Arrow Table
    auto vortex_file = vortex::VortexFile::Open(path);
    auto scan_builder = vortex_file.CreateScanBuilder();
    auto c_stream = std::move(scan_builder).IntoStream();
    GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(
        auto batch_reader, arrow::ImportRecordBatchReader(&c_stream));
    GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto table, batch_reader->ToTable());
    if (!column_indices.empty()) {
      // Select specified columns
      std::vector<std::shared_ptr<arrow::Field>> fields;
      std::vector<std::shared_ptr<arrow::ChunkedArray>> columns;
      for (auto idx : column_indices) {
        fields.push_back(table->field(idx));
        columns.push_back(table->column(idx));
      }
      auto schema = std::make_shared<arrow::Schema>(fields);
      table = arrow::Table::Make(schema, columns);
    }
    return table;
  }
#endif
  parquet::arrow::FileReaderBuilder builder;
  auto open_file_status = builder.OpenFile(path);
  if (!open_file_status.ok()) {
    return Status::Invalid("Failed to open file: ", path, " - ",
                           open_file_status.ToString());
  }
  builder.memory_pool(arrow::default_memory_pool());
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto reader, builder.Build());
  std::shared_ptr<arrow::Table> table;
#if defined(ARROW_VERSION) && ARROW_VERSION >= 24000000
  // ReadTable returning Status through an output parameter is deprecated
  // since Arrow 24.0.0; use the arrow::Result overloads instead.
  if (column_indices.empty()) {
    GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(table, reader->ReadTable());
  } else {
    GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(table,
                                         reader->ReadTable(column_indices));
  }
#else
  arrow::Status read_status;
  if (column_indices.empty()) {
    read_status = reader->ReadTable(&table);
  } else {
    read_status = reader->ReadTable(column_indices, &table);
  }
  if (!read_status.ok()) {
    return Status::Invalid("Failed to read table from file: ", path, " - ",
                           read_status.ToString());
  }
#endif
  return table;
}

Result<std::shared_ptr<arrow::Table>> FileSystem::ReadFileToTable(
    const std::string& path, FileType file_type,
    const util::FilterOptions& options) const noexcept {
#ifdef GRAPHAR_VORTEX
  if (file_type == FileType::VORTEX) {
    // Read via vortex-cxx with filter and projection pushdown
    try {
      auto vortex_file = vortex::VortexFile::Open(path);
      auto scan_builder = vortex_file.CreateScanBuilder();
      if (options.filter) {
        GAR_ASSIGN_OR_RAISE(auto file_schema,
                            detail::GetVortexFileSchema(vortex_file));
        GAR_ASSIGN_OR_RAISE(auto arrow_expr, options.filter->Evaluate());
        GAR_ASSIGN_OR_RAISE(auto vortex_expr,
                            detail::ToVortexExpr(arrow_expr, *file_schema));
        scan_builder.WithFilter(std::move(vortex_expr));
      }
      if (options.columns) {
        const auto& columns = options.columns->get();
        std::vector<std::string_view> fields;
        fields.reserve(columns.size());
        for (const auto& column : columns) {
          if (std::find(fields.begin(), fields.end(),
                        std::string_view(column)) != fields.end()) {
            return Status::Invalid("Duplicate column ", column);
          }
          fields.emplace_back(column);
        }
        scan_builder.WithProjection(
            vortex::expr::select(fields, vortex::expr::root()));
      }
      auto c_stream = std::move(scan_builder).IntoStream();
      GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(
          auto batch_reader, arrow::ImportRecordBatchReader(&c_stream));
      GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto table, batch_reader->ToTable());
      return table;
    } catch (const std::exception& e) {
      return Status::Invalid("Failed to read Vortex file ", path, ": ",
                             e.what());
    } catch (...) {
      return Status::Invalid("Failed to read Vortex file ", path);
    }
  }
#endif
  std::shared_ptr<ds::FileFormat> format = GetFileFormat(file_type);
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(
      auto factory, arrow::dataset::FileSystemDatasetFactory::Make(
                        arrow_fs_, {path}, format,
                        arrow::dataset::FileSystemFactoryOptions()));
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto dataset, factory->Finish());
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto scan_builder, dataset->NewScan());
#if ARROW_VERSION >= 21000000
  RETURN_NOT_ARROW_OK(arrow::compute::Initialize());
#endif
  // Apply the row filter and select the specified columns
  if (options.filter) {
    GAR_ASSIGN_OR_RAISE(auto filter, options.filter->Evaluate());
    RETURN_NOT_ARROW_OK(scan_builder->Filter(filter));
  }
  if (options.columns) {
    RETURN_NOT_ARROW_OK(scan_builder->Project(*options.columns));
  }

  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto scanner, scan_builder->Finish());
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto table, scanner->ToTable());
  // cast string array to large string array as we need concatenate chunks in
  // some places, e.g., in vineyard
  for (int i = 0; i < table->num_columns(); ++i) {
    std::shared_ptr<arrow::DataType> type = table->column(i)->type();
    if (type->id() == arrow::Type::STRING) {
      type = arrow::large_utf8();
    } else if (type->id() == arrow::Type::BINARY) {
      type = arrow::large_binary();
    }
    if (type->Equals(table->column(i)->type())) {
      continue;
    }
    // do casting
    auto field = table->field(i)->WithType(type);
    std::shared_ptr<arrow::ChunkedArray> chunked_array;

    if (table->num_rows() == 0) {
      GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(
          chunked_array, arrow::ChunkedArray::MakeEmpty(type));
    } else if (type->Equals(arrow::large_utf8())) {
      auto status = detail::CastToLargeOffsetArray<arrow::StringArray,
                                                   arrow::LargeStringArray>(
          table->column(i), type, chunked_array);
      GAR_RETURN_NOT_OK(status);
    } else if (type->Equals(arrow::large_binary())) {
      auto status = detail::CastToLargeOffsetArray<arrow::BinaryArray,
                                                   arrow::LargeBinaryArray>(
          table->column(i), type, chunked_array);
      GAR_RETURN_NOT_OK(status);
    } else {
      // noop
      chunked_array = table->column(i);
    }
    GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(table, table->RemoveColumn(i));
    GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(
        table, table->AddColumn(i, field, chunked_array));
  }
  return table;
}

template <typename T>
Result<T> FileSystem::ReadFileToValue(const std::string& path) const noexcept {
  T ret;
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto input,
                                       arrow_fs_->OpenInputStream(path));
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto bytes,
                                       input->Read(sizeof(T), &ret));
  ARROW_UNUSED(bytes);
  return ret;
}

template <>
Result<std::string> FileSystem::ReadFileToValue(
    const std::string& path) const noexcept {
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto access_file,
                                       arrow_fs_->OpenInputFile(path));
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto bytes, access_file->GetSize());
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto buffer,
                                       access_file->ReadAt(0, bytes));
  return buffer->ToString();
}

template <typename T>
Status FileSystem::WriteValueToFile(const T& value,
                                    const std::string& path) const noexcept {
  // try to create the directory, oss filesystem may not support this, ignore
  ARROW_UNUSED(arrow_fs_->CreateDir(path.substr(0, path.find_last_of("/"))));
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto ofstream,
                                       arrow_fs_->OpenOutputStream(path));
  RETURN_NOT_ARROW_OK(ofstream->Write(&value, sizeof(T)));
  RETURN_NOT_ARROW_OK(ofstream->Close());
  return Status::OK();
}

template <>
Status FileSystem::WriteValueToFile(const std::string& value,
                                    const std::string& path) const noexcept {
  // try to create the directory, oss filesystem may not support this, ignore
  ARROW_UNUSED(arrow_fs_->CreateDir(path.substr(0, path.find_last_of("/"))));
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto ofstream,
                                       arrow_fs_->OpenOutputStream(path));
  RETURN_NOT_ARROW_OK(ofstream->Write(value.c_str(), value.size()));
  RETURN_NOT_ARROW_OK(ofstream->Close());
  return Status::OK();
}

Status FileSystem::WriteTableToFile(
    const std::shared_ptr<arrow::Table>& table, FileType file_type,
    const std::string& path,
    const std::shared_ptr<WriterOptions>& options) const noexcept {
  // try to create the directory, oss filesystem may not support this, ignore
  ARROW_UNUSED(arrow_fs_->CreateDir(path.substr(0, path.find_last_of("/"))));
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto output_stream,
                                       arrow_fs_->OpenOutputStream(path));
  switch (file_type) {
  case FileType::CSV: {
    GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(
        auto writer,
        arrow::csv::MakeCSVWriter(output_stream.get(), table->schema(),
                                  options->getCsvOption()));
    RETURN_NOT_ARROW_OK(writer->WriteTable(*table));
    RETURN_NOT_ARROW_OK(writer->Close());
    break;
  }
  case FileType::PARQUET: {
    auto schema = table->schema();
    auto row_group_size = options->getParquetMaxRowGroupLength();
    RETURN_NOT_ARROW_OK(parquet::arrow::WriteTable(
        *table, arrow::default_memory_pool(), output_stream, row_group_size,
        options->getParquetWriterProperties(),
        options->getArrowWriterProperties()));
    break;
  }
#ifdef ARROW_ORC
  case FileType::ORC: {
    GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(
        auto writer, arrow::adapters::orc::ORCFileWriter::Open(
                         output_stream.get(), options->getOrcOption()));
    RETURN_NOT_ARROW_OK(writer->Write(*table));
    RETURN_NOT_ARROW_OK(writer->Close());
    break;
  }
#endif
#ifdef GRAPHAR_VORTEX
  case FileType::VORTEX: {
    // Close the Arrow output_stream first since vortex manages its own I/O
    RETURN_NOT_ARROW_OK(output_stream->Close());
    vortex::VortexWriteOptions write_options;
    try {
      detail::ApplyVortexWriteOptions(*options, &write_options);
    } catch (const std::exception& e) {
      return Status::Invalid("Invalid Vortex write options: ", e.what());
    } catch (...) { return Status::Invalid("Invalid Vortex write options"); }
    // Convert Arrow Table to ArrowArrayStream via Arrow C Data Interface
    auto batch_reader = std::make_shared<arrow::TableBatchReader>(*table);
    struct ArrowArrayStream c_stream;
    RETURN_NOT_ARROW_OK(
        arrow::ExportRecordBatchReader(batch_reader, &c_stream));
    // Write via vortex-cxx
    try {
      write_options.WriteArrayStream(c_stream, path);
    } catch (const std::exception& e) {
      return Status::Invalid("Failed to write Vortex file ", path, ": ",
                             e.what());
    } catch (...) {
      return Status::Invalid("Failed to write Vortex file ", path);
    }
    break;
  }
#endif
  default:
    return Status::Invalid("Unsupported file type: ",
                           FileTypeToString(file_type), " for writing.");
  }
  return Status::OK();
}

Status FileSystem::WriteLabelTableToFile(
    const std::shared_ptr<arrow::Table>& table,
    const std::string& path) const noexcept {
  // try to create the directory, oss filesystem may not support this, ignore
  ARROW_UNUSED(arrow_fs_->CreateDir(path.substr(0, path.find_last_of("/"))));
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto output_stream,
                                       arrow_fs_->OpenOutputStream(path));
  auto schema = table->schema();
  parquet::WriterProperties::Builder builder;
  builder.compression(arrow::Compression::type::ZSTD);  // enable compression
  builder.encoding(parquet::Encoding::RLE);
  auto row_group_size = builder.build()->max_row_group_length();
  RETURN_NOT_ARROW_OK(parquet::arrow::WriteTable(
      *table, arrow::default_memory_pool(), output_stream, row_group_size,
      builder.build(), parquet::default_arrow_writer_properties()));
  return Status::OK();
}

Status FileSystem::CopyFile(const std::string& src_path,
                            const std::string& dst_path) const noexcept {
  // try to create the directory, oss filesystem may not support this, ignore
  ARROW_UNUSED(
      arrow_fs_->CreateDir(dst_path.substr(0, dst_path.find_last_of("/"))));
  RETURN_NOT_ARROW_OK(arrow_fs_->CopyFile(src_path, dst_path));
  return Status::OK();
}

Result<IdType> FileSystem::GetFileNumOfDir(const std::string& dir_path,
                                           bool recursive) const noexcept {
  arrow::fs::FileSelector file_selector;
  file_selector.base_dir = dir_path;
  file_selector.allow_not_found = false;  // if dir_path not exist, return error
  file_selector.recursive = recursive;
  arrow::fs::FileInfoVector file_infos;
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(file_infos,
                                       arrow_fs_->GetFileInfo(file_selector));
  return static_cast<IdType>(file_infos.size());
}

Result<int64_t> FileSystem::GetFileRowCount(const std::string& path,
                                            FileType file_type) const noexcept {
#ifdef GRAPHAR_VORTEX
  if (file_type == FileType::VORTEX) {
    try {
      auto vortex_file = vortex::VortexFile::Open(path);
      return static_cast<int64_t>(vortex_file.RowCount());
    } catch (const std::exception& e) {
      return Status::Invalid("Failed to open Vortex file ", path, ": ",
                             e.what());
    } catch (...) {
      return Status::Invalid("Failed to open Vortex file ", path);
    }
  }
#endif
  if (file_type == FileType::PARQUET) {
    try {
      auto reader = parquet::ParquetFileReader::OpenFile(path);
      if (!reader || !reader->metadata()) {
        return Status::Invalid("Failed to open Parquet file ", path);
      }
      return static_cast<int64_t>(reader->metadata()->num_rows());
    } catch (const std::exception& e) {
      return Status::Invalid("Failed to open Parquet file ", path, ": ",
                             e.what());
    }
  }
  return Status::Invalid("GetFileRowCount is not supported for file type: ",
                         FileTypeToString(file_type));
}

Result<std::vector<FileStatistic>> FileSystem::GetFileStatistics(
    const std::string& path, FileType file_type) const noexcept {
  std::vector<FileStatistic> statistics;
#ifdef GRAPHAR_VORTEX
  if (file_type == FileType::VORTEX) {
    try {
      auto vortex_file = vortex::VortexFile::Open(path);
      auto stats = vortex_file.FileStatistics();
      statistics.reserve(stats.size());
      for (const auto& stat : stats) {
        statistics.push_back(
            FileStatistic{stat.column, stat.stat, stat.value, stat.exact});
      }
      return statistics;
    } catch (const std::exception& e) {
      return Status::Invalid("Failed to read Vortex footer ", path, ": ",
                             e.what());
    } catch (...) {
      return Status::Invalid("Failed to read Vortex footer ", path);
    }
  }
#endif
  return statistics;
}

Result<std::string> FileSystem::InspectFile(const std::string& path,
                                            FileType file_type) const noexcept {
  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(auto file_info,
                                       arrow_fs_->GetFileInfo(path));
  if (file_info.type() == arrow::fs::FileType::NotFound) {
    return Status::Invalid("File not found: ", path);
  }
  std::ostringstream out;
  out << "File: " << path << "\n";
  out << "Format: " << FileTypeToString(file_type) << "\n";
  out << "Size: " << file_info.size() << " bytes\n";
  if (file_type == FileType::PARQUET) {
    GAR_ASSIGN_OR_RAISE(auto row_count, GetFileRowCount(path, file_type));
    out << "RowCount: " << row_count << "\n";
    parquet::arrow::FileReaderBuilder builder;
    if (builder.OpenFile(path).ok()) {
      auto build_result = builder.Build();
      if (build_result.ok()) {
        auto reader = std::move(build_result).ValueOrDie();
        std::shared_ptr<arrow::Schema> schema;
        if (reader->GetSchema(&schema).ok() && schema) {
          out << "Schema:\n" << schema->ToString() << "\n";
        }
      }
    }
    return out.str();
  }
#ifdef GRAPHAR_VORTEX
  if (file_type == FileType::VORTEX) {
    try {
      auto vortex_file = vortex::VortexFile::Open(path);
      out << "RowCount: " << vortex_file.RowCount() << "\n";
      out << "DType: " << vortex_file.DTypeString() << "\n";
      auto stats = vortex_file.FileStatistics();
      if (stats.empty()) {
        out << "Statistics: <none>\n";
      } else {
        out << "Statistics:\n";
        std::string current_column;
        bool first = true;
        for (const auto& stat : stats) {
          if (first || stat.column != current_column) {
            current_column = stat.column;
            first = false;
            out << "  "
                << (current_column.empty() ? std::string("$") : current_column)
                << ":\n";
          }
          out << "    " << stat.stat << " = " << stat.value;
          if (!stat.exact) {
            out << " (inexact)";
          }
          out << "\n";
        }
      }
      return out.str();
    } catch (const std::exception& e) {
      return Status::Invalid("Failed to inspect Vortex file ", path, ": ",
                             e.what());
    } catch (...) {
      return Status::Invalid("Failed to inspect Vortex file ", path);
    }
  }
#endif
  return out.str();
}

FileSystem::~FileSystem() {}

Result<std::shared_ptr<FileSystem>> FileSystemFromUriOrPath(
    const std::string& uri_string, std::string* out_path) {
  if (uri_string.length() >= 1 && uri_string[0] == '/') {
    // if the uri_string is an absolute path, we need to create a local file
    GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(
        auto arrow_fs,
        arrow::fs::FileSystemFromUriOrPath(uri_string, out_path));
    // arrow would delete the last slash, so use uri string
    if (out_path != nullptr) {
      *out_path = uri_string;
    }
    return std::make_shared<FileSystem>(arrow_fs);
  }

  GAR_RETURN_ON_ARROW_ERROR_AND_ASSIGN(
      auto arrow_fs, arrow::fs::FileSystemFromUriOrPath(uri_string));
  auto uri = uri::parse_uri(uri_string);
  if (uri.error != uri::Error::None) {
    return Status::Invalid("Failed to parse URI: ", uri_string);
  }
  if (out_path != nullptr) {
    if (uri.scheme == "file" || uri.scheme == "hdfs" || uri.scheme.empty()) {
      *out_path = uri.path;
    } else if (uri.scheme == "s3" || uri.scheme == "gs") {
      // bucket name is the host, path is the path
      *out_path = uri.authority.host + uri.path;
    } else {
      return Status::Invalid("Unrecognized filesystem type in URI: ",
                             uri_string);
    }
  }
  return std::make_shared<FileSystem>(arrow_fs);
}

// arrow::fs::InitializeS3 and arrow::fs::FinalizeS3 need arrow_version >= 15
Status InitializeS3() {
#if defined(ARROW_VERSION) && ARROW_VERSION > 14000000
#if defined(ARROW_S3)
  auto options = arrow::fs::S3GlobalOptions::Defaults();
#endif
#else
  arrow::fs::S3GlobalOptions options;
  options.log_level = arrow::fs::S3LogLevel::Fatal;
#endif
#if defined(ARROW_VERSION) && ARROW_VERSION >= 15000000
#if defined(ARROW_S3)
  RETURN_NOT_ARROW_OK(arrow::fs::InitializeS3(options));
#endif
#endif
  return Status::OK();
}

Status FinalizeS3() {
#if defined(ARROW_VERSION) && ARROW_VERSION >= 15000000
#if defined(ARROW_S3)
  RETURN_NOT_ARROW_OK(arrow::fs::FinalizeS3());
#endif
#endif
  return Status::OK();
}

/// template specialization for std::string
template Result<IdType> FileSystem::ReadFileToValue<IdType>(
    const std::string&) const noexcept;
/// template specialization for std::string
template Status FileSystem::WriteValueToFile<IdType>(
    const IdType&, const std::string&) const noexcept;
}  // namespace graphar
