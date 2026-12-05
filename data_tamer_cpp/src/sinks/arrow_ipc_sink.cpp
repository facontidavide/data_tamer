#include "data_tamer_v2/sinks/arrow_ipc_sink.hpp"

#include "data_tamer_v2/sinks/mcap_sink.hpp"  // details::NumberedPath
#include "data_tamer_v2/types.hpp"

#include <algorithm>
#include <cerrno>
#include <cfloat>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

// nanoarrow is compiled into the library with hidden symbols and a symbol prefix
// (DATA_TAMER_ARROW in CMakeLists.txt). The pragma hides the instances of its C++
// templates (nanoarrow::internal::Unique) too: nothing of nanoarrow is exported. The
// standard headers that nanoarrow includes come first, so that the pragma does not
// hide the C library's declarations.
#if defined(__GNUC__)
#pragma GCC visibility push(hidden)
#endif
#include <nanoarrow/nanoarrow.h>
#include <nanoarrow/nanoarrow.hpp>
#include <nanoarrow/nanoarrow_ipc.h>
#include <nanoarrow/nanoarrow_ipc.hpp>
#if defined(__GNUC__)
#pragma GCC visibility pop
#endif

namespace DataTamer2
{
namespace
{
// Arrow's utf8 and list offsets are int32: a batch stays well below.
constexpr size_t kMaxBatchUnits = size_t(1) << 30;
constexpr size_t kHuge = std::numeric_limits<size_t>::max() / 4;

constexpr std::string_view kPrefix = "ArrowIPCSink: ";

[[noreturn]] void fail(const std::string& what)
{
  throw std::runtime_error(std::string(kPrefix) + what);
}

void check(ArrowErrorCode code, const char* what, const ArrowError* error = nullptr)
{
  if(code == NANOARROW_OK)
  {
    return;
  }
  std::string message = what;
  message += ": ";
  message += (error != nullptr && error->message[0] != '\0') ? error->message :
                                                               std::strerror(code);
  fail(message);
}

size_t saturatingAdd(size_t a, size_t b)
{
  return (a >= kHuge || b >= kHuge) ? kHuge : std::min(a + b, kHuge);
}

size_t saturatingMul(size_t a, size_t b)
{
  return (b != 0 && a > kHuge / b) ? kHuge : a * b;
}

//------------------------------------------------------------------
/// Reads the payload. The wire format is little-endian (docs/wire_format.md), like the
/// hosts this sink is built for (see the static_assert below).
struct Reader
{
  const uint8_t* data;
  size_t size;

  void need(size_t n) const
  {
    if(n > size)
    {
      fail("payload truncated: the snapshot does not match its schema");
    }
  }
  template <typename T>
  T read()
  {
    need(sizeof(T));
    T value;
    std::memcpy(&value, data, sizeof(T));
    data += sizeof(T);
    size -= sizeof(T);
    return value;
  }
  void skip(size_t n)
  {
    need(n);
    data += n;
    size -= n;
  }
};

#if defined(__BYTE_ORDER__)
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "ArrowIPCSink reads the "
                                                         "little-endian payload in host "
                                                         "order");
#endif

//------------------------------------------------------------------
/// A field of the schema, resolved: a custom type is expanded into its fields.
struct Node
{
  enum class Shape : uint8_t
  {
    Scalar,
    List,  // T[]: uint32 count, then the elements
    Fixed  // T[N]: N elements, no count
  };
  std::string name;
  BasicType type = BasicType::OTHER;
  Shape shape = Shape::Scalar;
  uint32_t fixed_size = 0;
  std::vector<Node> fields;     // the fields of a custom type
  size_t element_min_size = 0;  // the fewest bytes one element takes

  /// The fewest bytes the whole field takes.
  [[nodiscard]] size_t minSize() const
  {
    switch(shape)
    {
      case Shape::Scalar:
        return element_min_size;
      case Shape::List:
        return sizeof(uint32_t);
      case Shape::Fixed:
        return saturatingMul(element_min_size, fixed_size);
    }
    return 0;
  }
};

/// The node of `field`. `stack` holds the custom types being expanded, to refuse a type
/// that contains itself, which an Arrow schema cannot represent.
Node buildNode(const TypeField& field, const Schema& schema,
               std::vector<std::string>& stack)
{
  Node node;
  node.name = field.field_name;
  node.type = field.type;
  if(field.is_vector)
  {
    node.shape = field.array_size == 0 ? Node::Shape::List : Node::Shape::Fixed;
    node.fixed_size = field.array_size;
  }
  if(field.type == BasicType::STRING)
  {
    node.element_min_size = sizeof(uint32_t);
    return node;
  }
  if(field.type != BasicType::OTHER)
  {
    node.element_min_size = SizeOf(field.type);
    return node;
  }
  if(schema.custom_schemas.count(field.type_name) != 0)
  {
    fail("the custom type \"" + field.type_name +
         "\" has its own encoding, which Arrow cannot represent");
  }
  const auto it = schema.custom_types.find(field.type_name);
  if(it == schema.custom_types.end())
  {
    fail("the schema does not define the type \"" + field.type_name + "\"");
  }
  if(std::find(stack.begin(), stack.end(), field.type_name) != stack.end())
  {
    fail("the type \"" + field.type_name +
         "\" contains itself, which Arrow cannot represent");
  }
  stack.push_back(field.type_name);
  for(const auto& sub_field : it->second)
  {
    node.fields.push_back(buildNode(sub_field, schema, stack));
    node.element_min_size =
        saturatingAdd(node.element_min_size, node.fields.back().minSize());
  }
  stack.pop_back();
  return node;
}

//------------------------------------------------------------------
// Arrow schema

ArrowType arrowType(BasicType type)
{
  switch(type)
  {
    case BasicType::BOOL:
      return NANOARROW_TYPE_BOOL;
    case BasicType::CHAR:
    case BasicType::UINT8:
      return NANOARROW_TYPE_UINT8;
    case BasicType::INT8:
      return NANOARROW_TYPE_INT8;
    case BasicType::INT16:
      return NANOARROW_TYPE_INT16;
    case BasicType::UINT16:
      return NANOARROW_TYPE_UINT16;
    case BasicType::INT32:
      return NANOARROW_TYPE_INT32;
    case BasicType::UINT32:
      return NANOARROW_TYPE_UINT32;
    case BasicType::INT64:
      return NANOARROW_TYPE_INT64;
    case BasicType::UINT64:
      return NANOARROW_TYPE_UINT64;
    case BasicType::FLOAT32:
      return NANOARROW_TYPE_FLOAT;
    case BasicType::FLOAT64:
      return NANOARROW_TYPE_DOUBLE;
    case BasicType::STRING:
      return NANOARROW_TYPE_STRING;
    case BasicType::OTHER:
      return NANOARROW_TYPE_STRUCT;
  }
  return NANOARROW_TYPE_UNINITIALIZED;
}

void setElementType(ArrowSchema* element, const Node& node);

/// `schema` was initialized by its parent (ArrowSchemaSetTypeStruct()).
void setFieldSchema(ArrowSchema* schema, const Node& node, bool nullable)
{
  ArrowSchema* element = schema;
  if(node.shape == Node::Shape::List)
  {
    check(ArrowSchemaSetType(schema, NANOARROW_TYPE_LIST), "list schema");
    element = schema->children[0];
  }
  else if(node.shape == Node::Shape::Fixed)
  {
    check(ArrowSchemaSetTypeFixedSize(schema, NANOARROW_TYPE_FIXED_SIZE_LIST,
                                      static_cast<int32_t>(node.fixed_size)),
          "fixed size list schema");
    element = schema->children[0];
  }
  if(element != schema)
  {
    element->flags = 0;  // elements are never null
  }
  setElementType(element, node);
  check(ArrowSchemaSetName(schema, node.name.c_str()), "field name");
  schema->flags = nullable ? ARROW_FLAG_NULLABLE : 0;
}

void setElementType(ArrowSchema* element, const Node& node)
{
  if(node.type != BasicType::OTHER)
  {
    check(ArrowSchemaSetType(element, arrowType(node.type)), "field type");
    return;
  }
  check(ArrowSchemaSetTypeStruct(element, static_cast<int64_t>(node.fields.size())), "str"
                                                                                     "uct"
                                                                                     " sc"
                                                                                     "hem"
                                                                                     "a");
  for(size_t i = 0; i < node.fields.size(); i++)
  {
    setFieldSchema(element->children[i], node.fields[i], false);
  }
}

//------------------------------------------------------------------
// Text: invalid UTF-8 sequences become U+FFFD, one per maximal subpart (Unicode, ch. 3;
// the WHATWG decoder; Python's "replace"), as in the reference decoders.

/// Length of the valid sequence at `s[i]`, or 0 with `consumed` set to the bytes that
/// one U+FFFD replaces.
size_t utf8Sequence(std::string_view s, size_t i, size_t& consumed)
{
  const auto byte = [&](size_t k) { return static_cast<uint8_t>(s[k]); };
  const uint8_t lead = byte(i);
  if(lead < 0x80)
  {
    return 1;
  }
  size_t length = 0;
  uint8_t low = 0x80;
  uint8_t high = 0xBF;
  if(lead >= 0xC2 && lead <= 0xDF)
  {
    length = 2;
  }
  else if(lead >= 0xE0 && lead <= 0xEF)
  {
    length = 3;
    low = lead == 0xE0 ? 0xA0 : 0x80;
    high = lead == 0xED ? 0x9F : 0xBF;
  }
  else if(lead >= 0xF0 && lead <= 0xF4)
  {
    length = 4;
    low = lead == 0xF0 ? 0x90 : 0x80;
    high = lead == 0xF4 ? 0x8F : 0xBF;
  }
  else
  {
    consumed = 1;
    return 0;
  }
  for(size_t k = 1; k < length; k++)
  {
    const size_t at = i + k;
    const uint8_t lo = k == 1 ? low : 0x80;
    const uint8_t hi = k == 1 ? high : 0xBF;
    if(at >= s.size() || byte(at) < lo || byte(at) > hi)
    {
      consumed = k;
      return 0;
    }
  }
  return length;
}

/// `text` if it is valid UTF-8, else its repaired copy in `scratch`.
std::string_view validUtf8(std::string_view text, std::string& scratch)
{
  size_t i = 0;
  size_t consumed = 0;
  while(i < text.size())
  {
    const size_t length = utf8Sequence(text, i, consumed);
    if(length == 0)
    {
      break;
    }
    i += length;
  }
  if(i == text.size())
  {
    return text;
  }
  scratch.assign(text.substr(0, i));
  while(i < text.size())
  {
    const size_t length = utf8Sequence(text, i, consumed);
    if(length == 0)
    {
      scratch.append("\xEF\xBF\xBD");
      i += consumed;
    }
    else
    {
      scratch.append(text.substr(i, length));
      i += length;
    }
  }
  return scratch;
}

//------------------------------------------------------------------
// Decoding: measure() walks a field without appending, so that a snapshot that does
// not match its schema is refused before any column has grown; append() then cannot
// fail on the payload.

/// The elements a field holds: 1 for a scalar.
uint32_t elementCount(const Node& node, Reader& reader)
{
  switch(node.shape)
  {
    case Node::Shape::Scalar:
      return 1;
    case Node::Shape::List:
      return reader.read<uint32_t>();
    case Node::Shape::Fixed:
      return node.fixed_size;
  }
  return 0;
}

void measureElement(const Node& node, Reader& reader, size_t& units);

/// `units` grows by the list elements (the offsets that Arrow counts in int32).
void measure(const Node& node, Reader& reader, size_t& units)
{
  const uint32_t count = elementCount(node, reader);
  if(node.shape == Node::Shape::Scalar)
  {
    measureElement(node, reader, units);
    return;
  }
  units = saturatingAdd(units, count);
  if(node.element_min_size == 0)
  {
    return;  // elements of no byte (empty structs): nothing to read
  }
  if(count > reader.size / node.element_min_size)
  {
    fail("payload truncated: the snapshot does not match its schema");
  }
  if(node.type != BasicType::OTHER && node.type != BasicType::STRING)
  {
    reader.skip(size_t(count) * node.element_min_size);
    return;
  }
  for(uint32_t i = 0; i < count; i++)
  {
    measureElement(node, reader, units);
  }
}

void measureElement(const Node& node, Reader& reader, size_t& units)
{
  if(node.type == BasicType::STRING)
  {
    reader.skip(reader.read<uint32_t>());
  }
  else if(node.type == BasicType::OTHER)
  {
    for(const auto& field : node.fields)
    {
      measure(field, reader, units);
    }
  }
  else
  {
    reader.skip(node.element_min_size);
  }
}

struct AppendContext
{
  std::string scratch;  // repaired text
};

void appendElement(const Node& node, ArrowArray* array, Reader& reader,
                   AppendContext& context);

void append(const Node& node, ArrowArray* array, Reader& reader, AppendContext& context)
{
  if(node.shape == Node::Shape::Scalar)
  {
    appendElement(node, array, reader, context);
    return;
  }
  const uint32_t count = elementCount(node, reader);
  ArrowArray* element = array->children[0];
  if(node.element_min_size == 0)
  {
    check(ArrowArrayAppendEmpty(element, count), "append");
  }
  else
  {
    for(uint32_t i = 0; i < count; i++)
    {
      appendElement(node, element, reader, context);
    }
  }
  check(ArrowArrayFinishElement(array), "append");
}

void appendElement(const Node& node, ArrowArray* array, Reader& reader,
                   AppendContext& context)
{
  ArrowErrorCode code = NANOARROW_OK;
  switch(node.type)
  {
    case BasicType::BOOL:
      code = ArrowArrayAppendInt(array, reader.read<uint8_t>() != 0 ? 1 : 0);
      break;
    case BasicType::CHAR:
    case BasicType::UINT8:
      code = ArrowArrayAppendUInt(array, reader.read<uint8_t>());
      break;
    case BasicType::INT8:
      code = ArrowArrayAppendInt(array, reader.read<int8_t>());
      break;
    case BasicType::INT16:
      code = ArrowArrayAppendInt(array, reader.read<int16_t>());
      break;
    case BasicType::UINT16:
      code = ArrowArrayAppendUInt(array, reader.read<uint16_t>());
      break;
    case BasicType::INT32:
      code = ArrowArrayAppendInt(array, reader.read<int32_t>());
      break;
    case BasicType::UINT32:
      code = ArrowArrayAppendUInt(array, reader.read<uint32_t>());
      break;
    case BasicType::INT64:
      code = ArrowArrayAppendInt(array, reader.read<int64_t>());
      break;
    case BasicType::UINT64:
      code = ArrowArrayAppendUInt(array, reader.read<uint64_t>());
      break;
    case BasicType::FLOAT32:
      code = ArrowArrayAppendDouble(array, static_cast<double>(reader.read<float>()));
      break;
    case BasicType::FLOAT64:
      code = ArrowArrayAppendDouble(array, reader.read<double>());
      break;
    case BasicType::STRING: {
      const uint32_t size = reader.read<uint32_t>();
      reader.need(size);
      const std::string_view raw(reinterpret_cast<const char*>(reader.data), size);
      reader.skip(size);
      const std::string_view text = validUtf8(raw, context.scratch);
      ArrowStringView view;
      view.data = text.data();
      view.size_bytes = static_cast<int64_t>(text.size());
      code = ArrowArrayAppendString(array, view);
      break;
    }
    case BasicType::OTHER:
      for(size_t i = 0; i < node.fields.size(); i++)
      {
        append(node.fields[i], array->children[i], reader, context);
      }
      code = ArrowArrayFinishElement(array);
      break;
  }
  check(code, "append");
}

/// Letters, digits, '-', '_' and '.'; anything else becomes '_'.
std::string fileStem(const std::string& channel_name)
{
  std::string stem = channel_name;
  for(char& c : stem)
  {
    const bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    if(!keep)
    {
      c = '_';
    }
  }
  if(stem.empty() || stem.find_first_not_of('.') == std::string::npos)
  {
    stem = "channel" + stem;  // never "", "." or ".."
  }
  return stem;
}

}  // namespace

//------------------------------------------------------------------

// Hidden like the nanoarrow types it holds: no code outside this file uses it.
#if defined(__GNUC__) && !defined(_WIN32)
#define DATA_TAMER_ARROW_PRIVATE __attribute__((visibility("hidden")))
#else
#define DATA_TAMER_ARROW_PRIVATE
#endif

struct DATA_TAMER_ARROW_PRIVATE ArrowIPCSink::Pimpl
{
  struct Channel
  {
    Schema schema;
    std::vector<Node> fields;  // empty if `unsupported`
    std::string unsupported;   // why Arrow cannot represent the channel
    bool unsupported_reported = false;
    nanoarrow::UniqueSchema arrow_schema;

    // The batch being built: a struct array with the timestamp, then the fields.
    nanoarrow::UniqueArray batch;
    size_t rows = 0;
    size_t units = 0;  // payload bytes plus list elements
    std::chrono::steady_clock::time_point first_row;

    // The file, open from the first batch written to the last close.
    std::FILE* file = nullptr;
    nanoarrow::ipc::UniqueWriter writer;
    // A write failed: the channel is dropped until onStart().
    bool failed = false;
  };

  std::filesystem::path directory;
  Format format = Format::File;
  size_t max_rows = 4096;
  size_t max_units = 64 * 1024 * 1024;
  std::chrono::milliseconds max_age = std::chrono::seconds(1);

  std::map<uint64_t, Channel> channels;
  std::set<std::string> used_paths;
  std::vector<std::string> files;
  AppendContext context;
  mutable std::mutex mutex;

  void initChannel(Channel& channel, const Schema& schema)
  {
    channel.schema = schema;
    try
    {
      std::vector<std::string> stack;
      for(const auto& field : schema.fields)
      {
        channel.fields.push_back(buildNode(field, schema, stack));
      }
    }
    catch(const std::runtime_error& e)
    {
      channel.fields.clear();
      channel.unsupported = e.what() + kPrefix.size();  // the reason, without prefix
      return;
    }

    // The timestamp column takes a leading '_' until no field has its name.
    std::string timestamp_name = "timestamp";
    const auto taken = [&](const std::string& name) {
      return std::any_of(schema.fields.begin(), schema.fields.end(),
                         [&](const TypeField& f) { return f.field_name == name; });
    };
    while(taken(timestamp_name))
    {
      timestamp_name.insert(0, "_");
    }

    ArrowSchema* root = channel.arrow_schema.get();
    ArrowSchemaInit(root);
    check(ArrowSchemaSetTypeStruct(root, static_cast<int64_t>(schema.fields.size() + 1)),
          "schema");
    root->flags = 0;
    ArrowSchema* timestamp = root->children[0];
    check(ArrowSchemaSetTypeDateTime(timestamp, NANOARROW_TYPE_TIMESTAMP,
                                     NANOARROW_TIME_UNIT_NANO, nullptr),
          "timestamp schema");
    check(ArrowSchemaSetName(timestamp, timestamp_name.c_str()), "timestamp schema");
    timestamp->flags = 0;
    for(size_t i = 0; i < channel.fields.size(); i++)
    {
      setFieldSchema(root->children[i + 1], channel.fields[i], true);
    }

    nanoarrow::UniqueBuffer metadata;
    check(ArrowMetadataBuilderInit(metadata.get(), nullptr), "metadata");
    const auto add = [&](const char* key, const std::string& value) {
      ArrowStringView value_view;
      value_view.data = value.data();
      value_view.size_bytes = static_cast<int64_t>(value.size());
      check(ArrowMetadataBuilderAppend(metadata.get(), ArrowCharView(key), value_view),
            "metadata");
    };
    add("data_tamer.channel_name", schema.channel_name);
    add("data_tamer.schema_hash", std::to_string(schema.hash));
    add("data_tamer.schema", ToStr(schema));
    check(ArrowSchemaSetMetadata(root, reinterpret_cast<const char*>(metadata->data)),
          "metadata");
  }

  void startBatch(Channel& channel)
  {
    ArrowError error{};
    channel.batch.reset();
    check(
        ArrowArrayInitFromSchema(channel.batch.get(), channel.arrow_schema.get(), &error),
        "batch", &error);
    check(ArrowArrayStartAppending(channel.batch.get()), "batch");
  }

  void dropBatch(Channel& channel)
  {
    channel.batch.reset();
    channel.rows = 0;
    channel.units = 0;
  }

  std::string nextPath(const std::string& channel_name)
  {
    const char* extension = format == Format::File ? ".arrow" : ".arrows";
    const std::string base = (directory / (fileStem(channel_name) + extension)).string();
    if(used_paths.count(base) == 0)
    {
      return base;  // overwritten if it exists
    }
    std::error_code ec;
    for(size_t n = 1;; n++)
    {
      std::string path = details::NumberedPath(base, n);
      if(used_paths.count(path) == 0 && !std::filesystem::exists(path, ec))
      {
        return path;
      }
    }
  }

  void openFile(Channel& channel)
  {
    const std::string path = nextPath(channel.schema.channel_name);
    used_paths.insert(path);
    channel.file = std::fopen(path.c_str(), "wb");
    if(channel.file == nullptr)
    {
      fail("cannot open " + path + ": " + std::strerror(errno));
    }
    files.push_back(path);

    ArrowError error{};
    nanoarrow::ipc::UniqueOutputStream stream;
    // The sink closes the file itself, to see an error of fclose().
    check(ArrowIpcOutputStreamInitFile(stream.get(), channel.file, 0), "output stream");
    check(ArrowIpcWriterInit(channel.writer.get(), stream.get()), "writer");
    if(format == Format::File)
    {
      check(ArrowIpcWriterStartFile(channel.writer.get(), &error), "file header", &error);
    }
    check(ArrowIpcWriterWriteSchema(channel.writer.get(), channel.arrow_schema.get(),
                                    &error),
          "schema", &error);
  }

  /// Writes the end of the file (end-of-stream marker or footer) and closes it.
  /// Returns the first error, empty if none.
  std::string closeFile(Channel& channel)
  {
    if(channel.file == nullptr)
    {
      return {};
    }
    std::string message;
    ArrowError error{};
    // Both formats end the stream with its end-of-stream marker; the file format adds
    // the footer after it, as the Arrow specification lays a file out.
    ArrowErrorCode code =
        ArrowIpcWriterWriteArrayView(channel.writer.get(), nullptr, &error);
    if(code == NANOARROW_OK && format == Format::File)
    {
      code = ArrowIpcWriterFinalizeFile(channel.writer.get(), &error);
    }
    if(code != NANOARROW_OK)
    {
      message = std::string("closing the file: ") + error.message;
    }
    channel.writer.reset();
    const bool write_error = std::ferror(channel.file) != 0;
    if(std::fclose(channel.file) != 0 || write_error)
    {
      if(message.empty())
      {
        message = std::string("closing the file: ") + std::strerror(errno);
      }
    }
    channel.file = nullptr;
    return message;
  }

  /// Writes the buffered rows as one record batch. On a write error the channel is
  /// dropped until onStart(), and this throws.
  void writeBatch(Channel& channel)
  {
    if(channel.rows == 0)
    {
      return;
    }
    try
    {
      if(channel.file == nullptr)
      {
        openFile(channel);
      }
      ArrowError error{};
      check(ArrowArrayFinishBuildingDefault(channel.batch.get(), &error), "batch",
            &error);
      nanoarrow::UniqueArrayView view;
      check(ArrowArrayViewInitFromSchema(view.get(), channel.arrow_schema.get(), &error),
            "batch", &error);
      check(ArrowArrayViewSetArray(view.get(), channel.batch.get(), &error), "batch",
            &error);
      check(ArrowIpcWriterWriteArrayView(channel.writer.get(), view.get(), &error),
            "write", &error);
      // A crash keeps every batch that reached the file.
      if(std::fflush(channel.file) != 0)
      {
        fail(std::string("write: ") + std::strerror(errno));
      }
      dropBatch(channel);
    }
    catch(const std::runtime_error&)
    {
      dropBatch(channel);
      (void)closeFile(channel);
      channel.failed = true;
      throw;
    }
  }

  /// Writes every buffered batch, or only those older than max_age. Throws the first
  /// error after trying them all.
  void writeBatches(bool only_old)
  {
    const auto now = std::chrono::steady_clock::now();
    std::string first_error;
    for(auto& [hash, channel] : channels)
    {
      if(channel.rows == 0 ||
         (only_old && (max_age.count() == 0 || now - channel.first_row < max_age)))
      {
        continue;
      }
      try
      {
        writeBatch(channel);
      }
      catch(const std::runtime_error& e)
      {
        if(first_error.empty())
        {
          first_error = e.what();
        }
      }
    }
    if(!first_error.empty())
    {
      throw std::runtime_error(first_error);
    }
  }

  void addRow(Channel& channel, const Snapshot& snapshot)
  {
    const Schema& schema = channel.schema;
    if(snapshot.active_mask.size() * 8 < schema.fields.size())
    {
      fail("active mask shorter than the schema");
    }

    // First pass: is the payload complete, and how large is the row?
    Reader reader{ snapshot.payload.data(), snapshot.payload.size() };
    size_t units = snapshot.payload.size();
    for(size_t i = 0; i < schema.fields.size(); i++)
    {
      if(GetBit(snapshot.active_mask, i))
      {
        measure(channel.fields[i], reader, units);
      }
    }
    if(reader.size != 0)
    {
      fail("payload longer than its schema: the snapshot does not match it");
    }
    if(units > kMaxBatchUnits)
    {
      fail("snapshot too large for one Arrow record batch");
    }
    if(channel.rows != 0 && channel.units + units > max_units)
    {
      writeBatch(channel);
    }

    // Second pass: append.
    if(channel.rows == 0)
    {
      startBatch(channel);
      channel.first_row = std::chrono::steady_clock::now();
    }
    ArrowArray* root = channel.batch.get();
    reader = Reader{ snapshot.payload.data(), snapshot.payload.size() };
    try
    {
      check(ArrowArrayAppendInt(root->children[0], snapshot.timestamp.count()), "append");
      for(size_t i = 0; i < schema.fields.size(); i++)
      {
        ArrowArray* column = root->children[i + 1];
        if(GetBit(snapshot.active_mask, i))
        {
          append(channel.fields[i], column, reader, context);
        }
        else
        {
          check(ArrowArrayAppendNull(column, 1), "append");
        }
      }
      check(ArrowArrayFinishElement(root), "append");
    }
    catch(const std::runtime_error&)
    {
      dropBatch(channel);  // a column may have grown: the batch is inconsistent
      throw;
    }
    channel.rows++;
    channel.units += units;
    if(channel.rows >= max_rows)
    {
      writeBatch(channel);
    }
  }

  void stopAll()
  {
    std::string first_error;
    try
    {
      writeBatches(false);
    }
    catch(const std::runtime_error& e)
    {
      first_error = e.what();
    }
    for(auto& [hash, channel] : channels)
    {
      std::string error = closeFile(channel);
      if(first_error.empty() && !error.empty())
      {
        first_error = std::string(kPrefix) + error;
      }
    }
    if(!first_error.empty())
    {
      throw std::runtime_error(first_error);
    }
  }
};

ArrowIPCSink::ArrowIPCSink(const std::string& directory, Format format)
  : _p(std::make_unique<Pimpl>())
{
  _p->directory = directory;
  _p->format = format;
  std::error_code ec;
  std::filesystem::create_directories(_p->directory, ec);
  if(ec || !std::filesystem::is_directory(_p->directory))
  {
    fail("cannot create the directory " + directory +
         (ec ? ": " + ec.message() : std::string()));
  }
}

ArrowIPCSink::~ArrowIPCSink()
{
  // The worker called onStop() already; this only covers a sink never attached to one.
  try
  {
    std::scoped_lock lk(_p->mutex);
    _p->stopAll();
  }
  catch(...)
  {}
}

void ArrowIPCSink::setMaxRowsPerBatch(size_t rows)
{
  std::scoped_lock lk(_p->mutex);
  _p->max_rows = std::max<size_t>(rows, 1);
}

void ArrowIPCSink::setMaxBatchBytes(size_t bytes)
{
  std::scoped_lock lk(_p->mutex);
  _p->max_units = std::min(bytes, kMaxBatchUnits);
}

void ArrowIPCSink::setMaxBatchAge(std::chrono::milliseconds age)
{
  std::scoped_lock lk(_p->mutex);
  _p->max_age = std::max(age, std::chrono::milliseconds(0));
}

void ArrowIPCSink::flush()
{
  std::scoped_lock lk(_p->mutex);
  _p->writeBatches(false);
}

std::vector<std::string> ArrowIPCSink::files() const
{
  std::scoped_lock lk(_p->mutex);
  return _p->files;
}

void ArrowIPCSink::onSchema(const Schema& schema)
{
  std::scoped_lock lk(_p->mutex);
  if(_p->channels.count(schema.hash) != 0)
  {
    return;  // the same channel attached again
  }
  // Built aside: a throw (out of memory) leaves no half-built channel behind.
  Pimpl::Channel channel;
  _p->initChannel(channel, schema);
  _p->channels.emplace(schema.hash, std::move(channel));
}

void ArrowIPCSink::onSnapshot(const SnapshotRef& ref)
{
  std::scoped_lock lk(_p->mutex);
  const Snapshot& snapshot = *ref;
  const auto it = _p->channels.find(snapshot.schema_hash);
  if(it == _p->channels.end())
  {
    fail("snapshot of an unknown schema");
  }
  auto& channel = it->second;
  std::string error;
  if(!channel.unsupported.empty())
  {
    if(!channel.unsupported_reported)
    {
      channel.unsupported_reported = true;
      error = std::string(kPrefix) + "channel \"" + channel.schema.channel_name +
              "\" not recorded: " + channel.unsupported;
    }
  }
  else if(!channel.failed)
  {
    try
    {
      _p->addRow(channel, snapshot);
    }
    catch(const std::runtime_error& e)
    {
      error = e.what();
    }
  }
  // Other channels may have waited long enough, also when this row failed.
  try
  {
    _p->writeBatches(true);
  }
  catch(const std::runtime_error& e)
  {
    if(error.empty())
    {
      error = e.what();
    }
  }
  if(!error.empty())
  {
    throw std::runtime_error(error);
  }
}

void ArrowIPCSink::onStop()
{
  std::scoped_lock lk(_p->mutex);
  _p->stopAll();
}

void ArrowIPCSink::onStart()
{
  std::scoped_lock lk(_p->mutex);
  for(auto& [hash, channel] : _p->channels)
  {
    channel.failed = false;
  }
}

}  // namespace DataTamer2
