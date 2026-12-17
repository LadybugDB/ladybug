#include "processor/operator/persistent/writer/parquet/interval_column_writer.h"

#include <algorithm>

#include "common/exception/runtime.h"
#include "common/serializer/serializer.h"
#include "common/types/temporal_arith.h"

namespace lbug {
namespace processor {

void IntervalColumnWriter::writeParquetInterval(common::interval_t input, uint8_t* result) {
    if (input.days < 0 || input.months < 0 || input.micros < 0) {
        throw common::RuntimeException{"Parquet files do not support negative intervals"};
    }
    if (input.micros % 1000 != 0) {
        throw common::RuntimeException{
            "Parquet files do not support INTERVAL values with microsecond precision"};
    }
    int64_t days = input.days;
    int64_t millis = input.micros / common::Interval::MICROS_PER_MSEC;
    if (millis > UINT32_MAX) {
        // Interval equality counts 24 hours as one day, so whole days can move to the days
        // field without changing the value. The Parquet reader reads days back into an int32.
        constexpr int64_t MSECS_PER_DAY =
            common::Interval::MICROS_PER_DAY / common::Interval::MICROS_PER_MSEC;
        auto carriedDays = std::min(millis / MSECS_PER_DAY, int64_t{INT32_MAX} - days);
        days += carriedDays;
        millis -= carriedDays * MSECS_PER_DAY;
    }
    if (millis > UINT32_MAX) {
        common::temporal::throwOutOfRange(common::temporal::Kind::INTERVAL);
    }
    uint32_t dataToStore = 0;
    dataToStore = input.months;
    memcpy(result, &dataToStore, sizeof(dataToStore));
    dataToStore = static_cast<uint32_t>(days);
    result += sizeof(dataToStore);
    memcpy(result, &dataToStore, sizeof(dataToStore));
    dataToStore = static_cast<uint32_t>(millis);
    result += sizeof(dataToStore);
    memcpy(result, &dataToStore, sizeof(dataToStore));
}

void IntervalColumnWriter::writeVector(common::Serializer& bufferedSerializer,
    ColumnWriterStatistics* /*state*/, ColumnWriterPageState* /*pageState*/,
    common::ValueVector* vector, uint64_t chunkStart, uint64_t chunkEnd) {
    uint8_t tmpIntervalBuf[common::ParquetConstants::PARQUET_INTERVAL_SIZE];
    for (auto r = chunkStart; r < chunkEnd; r++) {
        auto pos = getVectorPos(vector, r);
        if (!vector->isNull(pos)) {
            writeParquetInterval(vector->getValue<common::interval_t>(pos), tmpIntervalBuf);
            bufferedSerializer.write(tmpIntervalBuf,
                common::ParquetConstants::PARQUET_INTERVAL_SIZE);
        }
    }
}

} // namespace processor
} // namespace lbug
