#pragma once

#include "data_tamer_v2/data_sink.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace DataTamer2
{

/**
 * @brief EXPERIMENTAL. Saves the snapshots as Apache Arrow IPC files, one per channel,
 * written with nanoarrow. Available only when the library is built with
 * `-DDATA_TAMER_ARROW=ON`, which defines `DATA_TAMER_HAS_ARROW`.
 *
 * Each channel (each schema hash) goes into its own file in `directory`, named after
 * the channel: "<directory>/<channel name>.arrow" (Format::File) or ".arrows"
 * (Format::Stream). Characters other than letters, digits, '-', '_' and '.' become
 * '_'. A name this sink has used already (two channels with the same name, a schema
 * change, a restart) gets a number, as MCAPSink's rollover files do
 * ("motors_1.arrow"), and numbered names that exist are skipped. A first name that
 * exists is overwritten.
 *
 * A file holds one record batch per flush. Its columns are:
 * - "timestamp": `timestamp[ns]` without a time zone, the snapshot's timestamp. If a
 *   field has that name already, the column takes a leading '_' until it is unique.
 * - one column per top-level field of the schema, named as the field (a path such as
 *   "arm/joint_1" stays one name), null in the rows where the field was disabled.
 *
 * Types: bool, int8..int64, uint8..uint64, float32 and float64 map to the Arrow type of
 * that name; char to uint8 (a byte, no charset); string to utf8, with invalid UTF-8
 * sequences replaced by U+FFFD, as the reference decoders do; `T[]` to `list<T>`;
 * `T[N]` to `fixed_size_list<T, N>`; a custom type to a struct of its fields. The schema
 * metadata holds "data_tamer.channel_name", "data_tamer.schema_hash" (decimal) and
 * "data_tamer.schema" (the schema text, docs/wire_format.md).
 *
 * A channel that Arrow cannot represent (a custom type with an opaque ENCODING:, or a
 * type that contains itself) is not recorded: its first snapshot throws, and is
 * counted in SinkWorker::errors(); later ones are dropped silently. A snapshot that
 * does not match its schema throws, is counted and is not written. A write error throws
 * once, closes that channel's file and drops the channel until SinkWorker::start().
 *
 * Rows are buffered on the worker thread and written as a record batch when
 * setMaxRowsPerBatch() rows or setMaxBatchBytes() bytes are buffered, when the oldest
 * row is older than setMaxBatchAge() (checked at each snapshot of any channel), at
 * flush(), and at SinkWorker::stop(). A crash loses the buffered rows. Format::Stream
 * keeps every written batch readable after a crash; Format::File (the default, the
 * Feather v2 format that pyarrow.feather, polars.read_ipc and DuckDB read) needs the
 * footer that stop() writes.
 *
 * SinkWorker::stop() writes the buffered rows and closes the files. SinkWorker::start()
 * after a stop() opens new numbered files at the next snapshot of each channel.
 */
class ArrowIPCSink : public DataSink
{
public:
  enum class Format : uint8_t
  {
    /// Arrow IPC file format (".arrow", Feather v2): random access, footer on close.
    File,
    /// Arrow IPC stream format (".arrows"): any prefix of whole batches is readable.
    Stream
  };

  /**
   * @brief Writes into `directory`, created if missing. Throws std::runtime_error if
   * it cannot be created. Files are opened at the first snapshot of each channel.
   */
  explicit ArrowIPCSink(std::string const& directory, Format format = Format::File);

  /// Ready-to-attach sink: SinkWorker::create<ArrowIPCSink>(directory, format).
  static std::shared_ptr<SinkWorkerOf<ArrowIPCSink>> create(std::string const& directory,
                                                            Format format = Format::File)
  {
    return SinkWorker::create<ArrowIPCSink>(directory, format);
  }

  ~ArrowIPCSink() override;

  /// Write a batch once a channel has buffered this many rows (default 4096, at least 1).
  void setMaxRowsPerBatch(size_t rows);

  /// Write a batch before the buffered payload bytes of a channel exceed this
  /// (default 64 MiB, at most 1 GiB: Arrow's 32-bit offsets bound a batch).
  void setMaxBatchBytes(size_t bytes);

  /// Write a channel's batch once its oldest buffered row is this old (steady clock).
  /// Default 1 second; zero disables the check.
  void setMaxBatchAge(std::chrono::milliseconds age);

  /// Write the buffered rows of every channel now. Throws std::runtime_error on a write
  /// error. Can be called from any thread.
  void flush();

  /// The files this sink has opened, in order.
  [[nodiscard]] std::vector<std::string> files() const;

protected:
  void onSchema(Schema const& schema) override;
  void onSnapshot(const SnapshotRef& snapshot) override;
  /// Writes the buffered rows and closes every file.
  void onStop() override;
  /// Files are reopened, with new names, at the next snapshot of each channel.
  void onStart() override;

private:
  struct Pimpl;
  std::unique_ptr<Pimpl> _p;
};

}  // namespace DataTamer2
