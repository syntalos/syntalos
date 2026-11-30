/*
 * Copyright (C) 2019-2026 Matthias Klumpp <matthias@tenstral.net>
 *
 * Licensed under the GNU Lesser General Public License Version 3
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation, either version 3 of the license, or
 * (at your option) any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this software.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <memory>
#include <string>
#include <vector>
#include <concepts>
#include <charconv>
#include <cstdint>
#include <cassert>
#include <array>
#include <cmath>
#include <type_traits>
#include <tuple>
#include <utility>

#include "datactl/syclock.h"
#include "datactl/binarystream.h"
#include "datactl/eigenaux.h"
#include "datactl/flags.h"

namespace Syntalos
{

/**
 * Opt-in trait for buffer-reuse in DataStream<T>.
 *
 * When supports_buffer_reuse<T>::value is true, DataStream<T> holds a single
 * per-stream scratch object of type T and calls T::fromMemoryInto() on every
 * received raw buffer instead of constructing a fresh T.  This avoids a
 * malloc/free round-trip for types that carry large heap-allocated payloads
 * (e.g. Frame's cv::Mat pixel buffer).
 *
 * To opt a type in:
 *   1. Implement  static void T::fromMemoryInto(const void*, size_t, T&)
 *   that deserializes into an existing T, reusing its internal buffers
 *   when the incoming data fits and the buffer is exclusively owned.
 *   REMEMBER TO CHECK REFCOUNT OF TARGET OBJECT BEFORE WRITING!!!
 *   2. Add a full specialization of supports_buffer_reuse below.
 */
template<typename T>
struct supports_buffer_reuse : std::false_type {};

// Frame carries a cv::Mat whose pixel buffer can be reused
struct Frame;
template<>
struct supports_buffer_reuse<Frame> : std::true_type {};

/**
 * @brief The ModuleState enum
 *
 * Describes the state a module can be in. The state is usually displayed
 * to the user via a module indicator widget.
 */
enum class ModuleState : uint8_t {
    UNKNOWN,      /// Module is in an unknown state
    INITIALIZING, /// Module is initializing after being added
    IDLE,         /// Module is inactive and not started
    PREPARING,    /// Module is preparing a run
    DORMANT,      /// The module is inactive for this run, as it has no work to do
    READY,        /// Everything is prepared, we are ready to start
    RUNNING,      /// Module is running
    ERROR         /// Module failed to run / is in an error state
};

std::string toString(ModuleState state);

/**
 * @brief Base interface for all data types
 *
 * This structure defines basic interfaces that data types
 * need to possess.
 */
struct BaseDataType {
public:
    virtual ~BaseDataType() = default;

protected:
    BaseDataType() = default;
    BaseDataType(const BaseDataType &) = default;
    BaseDataType &operator=(const BaseDataType &) = default;
    BaseDataType(BaseDataType &&) noexcept = default;
    BaseDataType &operator=(BaseDataType &&) noexcept = default;

public:
    /**
     * @brief The TypeId enum
     *
     * Describes the type of data that is being transferred,
     * and provides the needed type reflection in a very efficient
     * way to allow for type checks in hot code paths.
     */
    enum TypeId {
        Unknown,
        ControlCommand,
        TableRow,
        Frame,
        LineCommand,
        LineReading,
        SignalBlockI16,
        SignalBlockU16,
        SignalBlockI32,
        SignalBlockF32,
        Last
    };

    static bool typeIdIsValid(int value)
    {
        return value >= 1 && value < TypeId::Last;
    }

    static std::string typeIdToString(int value);
    static std::string typeIdToString(TypeId value);
    static TypeId typeIdFromString(const std::string &str);

    /**
     * Unique ID for the respective data type.
     */
    [[nodiscard]] virtual TypeId typeId() const = 0;

    /**
     * @brief Calculate the size of the data in memory
     *
     * Quickly calculate the maximum size this data occupies
     * in memory. This will be used to allocate appropriate
     * shared memory blocks in advance.
     * Return -1 if the size is unknown.
     */
    [[nodiscard]] virtual ssize_t memorySize() const
    {
        // Size is not known in advance
        return -1;
    }

    /**
     * @brief Write the data to a memory block
     *
     * Write the data to a memory block. The required size of the
     * block is given by the memorySize() method, but a larger size
     * can be passed if needed.
     *
     * Return true if the data was written successfully.
     */
    virtual bool writeToMemory(void *memory, ssize_t size = -1) const
    {
        return false;
    };

    /**
     * @brief Serialize the data to a byte array
     *
     * Serialize the data to a byte array for local transmission.
     */
    virtual bool toBytes(ByteVector &output) const = 0;

    /**
     * @brief Approximate in-memory footprint of this item, in bytes.
     *
     * Used purely for monitoring (e.g. estimating connection backlog memory
     * pressure). Unlike memorySize() this is only an estimate and carries no
     * allocation contract.
     * Defaults to memorySize() when a type reports an exact size, otherwise
     * returns a very small size.
     */
    [[nodiscard]] virtual size_t approxMemorySize() const
    {
        const auto msz = memorySize();
        return msz > 0 ? static_cast<size_t>(msz) : sizeof(BaseDataType);
    }
};

/**
 * @brief Helper macro to define a Syntalos stream data type.
 */
#define SY_DEFINE_DATA_TYPE(TypeName)                    \
public:                                                  \
    BaseDataType::TypeId typeId() const override         \
    {                                                    \
        return BaseDataType::TypeName;                   \
    }                                                    \
    static constexpr BaseDataType::TypeId staticTypeId() \
    {                                                    \
        return BaseDataType::TypeName;                   \
    }                                                    \
    static constexpr const char *staticTypeName()        \
    {                                                    \
        return #TypeName;                                \
    }                                                    \
                                                         \
private:                                                 \
    TypeName(const TypeName &) = default;                \
    TypeName &operator=(const TypeName &) = default;     \
                                                         \
public:                                                  \
    TypeName(TypeName &&) noexcept = default;            \
    TypeName &operator=(TypeName &&) noexcept = default; \
    [[nodiscard]] TypeName clone() const                 \
    {                                                    \
        return TypeName(*this);                          \
    }

/**
 * @brief Check if a type supports explicit cloning semantics.
 */
template<typename T>
concept supports_explicit_clone = requires(const T &obj) {
    { obj.clone() } -> std::same_as<T>;
};

/**
 * @brief Helper function to get the type ID of a data type
 */
template<typename T>
constexpr int syDataTypeId()
    requires std::is_base_of_v<BaseDataType, T>
{
    return T::staticTypeId();
}

/**
 * @brief Convenience function to deserialize a data type from memory
 */
template<typename T>
T deserializeFromMemory(const void *memory, size_t size)
    requires std::is_base_of_v<BaseDataType, T>
{
    return T::fromMemory(memory, size);
}

/**
 * @brief The ControlCommandKind enum
 *
 * Basic operations to control a module from another module.
 */
enum class ControlCommandKind {
    UNKNOWN,
    START, /// Start an operation
    PAUSE, /// Pause an operation, can be resumed with START
    STOP,  /// Stop an operation
    STEP,  /// Advance operation by one step
    CUSTOM
};

// Forward declarations
struct Frame;
struct SignalBlockI16;
struct SignalBlockU16;

/**
 * @brief A control command to a module.
 *
 * Generic data type to stream commands to other modules.
 */
struct ControlCommand final : BaseDataType {
    SY_DEFINE_DATA_TYPE(ControlCommand)

    ControlCommandKind kind{ControlCommandKind::UNKNOWN}; /// The command type
    milliseconds_t duration; /// Duration of the command before resetting to the previous state (zero for infinite)
    std::string command;     /// Custom command name, if in custom mode

    explicit ControlCommand()
        : duration(0)
    {
    }
    explicit ControlCommand(ControlCommandKind ckind)
        : kind(ckind),
          duration(0)
    {
    }

    void setDuration(ulong value)
    {
        duration = milliseconds_t(value);
    }

    [[nodiscard]] ulong getDurationAsInt() const
    {
        return duration.count();
    }

    bool toBytes(ByteVector &output) const override
    {
        BinaryStreamWriter stream(output);

        stream.write(kind);
        stream.write(static_cast<uint64_t>(duration.count()));
        stream.write(command);

        return true;
    }

    static ControlCommand fromMemory(const void *memory, size_t size)
    {
        ControlCommand obj;
        BinaryStreamReader stream(memory, size);

        uint64_t durationValue;
        stream.read(obj.kind);
        stream.read(durationValue);
        stream.read(obj.command);
        obj.duration = milliseconds_t(durationValue);

        return obj;
    }

    [[nodiscard]] size_t approxMemorySize() const override
    {
        return sizeof(kind) + sizeof(duration) + command.size();
    }
};

/**
 * @brief A new row  for a table
 *
 * Generic type emitted for adding a table row.
 */
struct TableRow final : BaseDataType {
    SY_DEFINE_DATA_TYPE(TableRow)

    std::vector<std::string> data;

    explicit TableRow() = default;
    explicit TableRow(const std::vector<std::string> &row)
        : data(row)
    {
    }

    void reserve(int size)
    {
        data.reserve(size);
    }

    void append(const std::string &t)
    {
        data.push_back(t);
    }

    [[nodiscard]] int length() const
    {
        return data.size();
    }

    bool toBytes(ByteVector &output) const override
    {
        BinaryStreamWriter stream(output);

        stream.write(data);

        return true;
    }

    static TableRow fromMemory(const void *memory, size_t size)
    {
        TableRow obj;
        BinaryStreamReader stream(memory, size);

        stream.read(obj.data);

        return obj;
    }

    [[nodiscard]] size_t approxMemorySize() const override
    {
        // only for memory-pressure guesses, does not need to be exact at all
        return data.size() > 0 ? data.size() * data[0].length() : 1;
    }
};

/**
 * @brief The LineCommandKind enum
 *
 * Type of operation requested on a hardware signal line / channel / pin.
 */
enum class LineCommandKind {
    UNKNOWN,
    SET_MODE,            /// Configure line direction / mode
    WRITE_DIGITAL,       /// Set a digital line to a value (0/1)
    WRITE_ANALOG,        /// Set an analog line to a value
    WRITE_DIGITAL_PULSE, /// Pulse a digital line for `duration` (value = level during pulse)
    WRITE_ANALOG_PULSE,  /// Drive an analog line at `value` for `duration` (for stim devices)
    CUSTOM               /// Arbitrary device-defined payload carried in `extra`
};

/**
 * @brief Individual mode bits for LineCommandKind::SetMode.
 *
 * Composable bit flags describing how a line should be configured.
 * Only meaningful for SetMode; ignored for other command kinds.
 */
enum class LineModeFlag : uint32_t {
    NONE = 0,
    /// Line is an input
    IS_INPUT = 1u << 0,
    /// Line is an output
    IS_OUTPUT = 1u << 1,
    /// Input keeps the pull resistor the device module configured for the line, or has
    /// none if there is no such configuration (inputs only)
    PULL_DEFAULT = 1u << 2,
    /// Input pull-up enabled (inputs only)
    PULL_UP = 1u << 3,
    /// Input pull-down enabled (inputs only)
    PULL_DOWN = 1u << 4,
    /// Line carries an analog value (ADC input / DAC or PWM output) instead of a digital level
    ANALOG = 1u << 5,
};

using LineModeFlags = Flags<LineModeFlag>;

/**
 * @brief Command issued to a hardware signal line / channel / pin.
 *
 * Generic, protocol-agnostic outbound control message.
 */
struct LineCommand final : BaseDataType {
    SY_DEFINE_DATA_TYPE(LineCommand)

    LineCommandKind kind{LineCommandKind::UNKNOWN};
    uint16_t lineId{0};                      /// Hardware line/channel/pin number
    uint32_t value{0};                       /// Digital: 0/1; analog: DAC code
    microseconds_t duration{};               /// Pulse duration for *Pulse kinds
    LineModeFlags flags{LineModeFlag::NONE}; /// SetMode only
    ByteVector extra;                        /// DeviceSpecific payload

    explicit LineCommand() = default;

    explicit LineCommand(LineCommandKind k)
        : kind(k)
    {
    }

    LineCommand(LineCommandKind k, uint16_t line)
        : kind(k),
          lineId(line)
    {
    }

    LineCommand(LineCommandKind k, uint16_t line, uint32_t v)
        : kind(k),
          lineId(line),
          value(v)
    {
    }

    bool toBytes(ByteVector &output) const override
    {
        BinaryStreamWriter stream(output);

        stream.write(kind);
        stream.write(lineId);
        stream.write(value);
        stream.write(static_cast<int64_t>(duration.count()));
        stream.write(flags.toInt());
        stream.write(extra);

        return true;
    }

    static LineCommand fromMemory(const void *memory, size_t size)
    {
        LineCommand obj;
        BinaryStreamReader stream(memory, size);

        int64_t durationUs;
        uint32_t flagsRaw;
        stream.read(obj.kind);
        stream.read(obj.lineId);
        stream.read(obj.value);
        stream.read(durationUs);
        stream.read(flagsRaw);
        stream.read(obj.extra);
        obj.duration = microseconds_t(durationUs);
        obj.flags = LineModeFlags(flagsRaw);

        return obj;
    }
};

/**
 * @brief Scalar reading from a hardware signal line at a moment in time.
 *
 * Inbound counterpart to LineCommand. Used for single timestamped
 * observations from a hardware line; bulk multi-channel acquisitions
 * should use {Int,Float}SignalBlock instead.
 */
struct LineReading final : BaseDataType {
    SY_DEFINE_DATA_TYPE(LineReading)

    uint16_t lineId{0};
    uint32_t value{0};
    microseconds_t time{};

    explicit LineReading() = default;

    bool toBytes(ByteVector &output) const override
    {
        BinaryStreamWriter stream(output);

        stream.write(lineId);
        stream.write(value);
        stream.write(static_cast<int64_t>(time.count()));

        return true;
    }

    static LineReading fromMemory(const void *memory, size_t size)
    {
        LineReading obj;
        BinaryStreamReader stream(memory, size);

        int64_t timeUs;
        stream.read(obj.lineId);
        stream.read(obj.value);
        stream.read(timeUs);
        obj.time = microseconds_t(timeUs);

        return obj;
    }
};

/**
 * @brief Type of a signal from a signal source.
 *
 * This is usually set in the metadata of a data stream.
 */
enum class SignalDataType {
    Amplifier,
    AuxInput,
    SupplyVoltage,
    BoardAdc,
    BoardDigIn,
    BoardDigOut
};

/**
 * @brief A block of 16-bit signed integer signal data with timestamps.
 *
 * Used by DAQ hardware that natively produces signed 16-bit samples.
 */
struct SignalBlockI16 final : BaseDataType {
    SY_DEFINE_DATA_TYPE(SignalBlockI16)

    VectorXu64 timestamps;
    MatrixXi16 data;

    explicit SignalBlockI16(uint sampleCount = 60, uint channelCount = 1)
    {
        assert(channelCount > 0);
        timestamps.resize(sampleCount);
        data.resize(sampleCount, channelCount);
    }

    [[nodiscard]] size_t length() const
    {
        return timestamps.size();
    }

    [[nodiscard]] size_t rows() const
    {
        return data.rows();
    }

    [[nodiscard]] size_t cols() const
    {
        return data.cols();
    }

    [[nodiscard]] ssize_t memorySize() const override
    {
        // exact serialized size, matching serializeEigen() used in writeToMemory()
        return serializedEigenSize(timestamps) + serializedEigenSize(data);
    }

    bool writeToMemory(void *memory, ssize_t size = -1) const override
    {
        return writeEigenPairToMemory(memory, size, timestamps, data);
    }

    bool toBytes(ByteVector &output) const override
    {
        BinaryStreamWriter stream(output);

        serializeEigen(stream, timestamps);
        serializeEigen(stream, data);

        return true;
    }

    static SignalBlockI16 fromMemory(const void *memory, size_t size)
    {
        SignalBlockI16 obj;
        BinaryStreamReader stream(memory, size);

        obj.timestamps = deserializeEigen<VectorXu64>(stream);
        obj.data = deserializeEigen<MatrixXi16>(stream);

        return obj;
    }
};

/**
 * @brief A block of 16-bit unsigned integer signal data with timestamps.
 *
 * Used by DAQ hardware that natively produces 16-bit samples.
 */
struct SignalBlockU16 final : BaseDataType {
    SY_DEFINE_DATA_TYPE(SignalBlockU16)

    VectorXu64 timestamps;
    MatrixXu16 data;

    explicit SignalBlockU16(uint sampleCount = 60, uint channelCount = 1)
    {
        assert(channelCount > 0);
        timestamps.resize(sampleCount);
        data.resize(sampleCount, channelCount);
    }

    [[nodiscard]] size_t length() const
    {
        return timestamps.size();
    }

    [[nodiscard]] size_t rows() const
    {
        return data.rows();
    }

    [[nodiscard]] size_t cols() const
    {
        return data.cols();
    }

    [[nodiscard]] ssize_t memorySize() const override
    {
        // exact serialized size, matching serializeEigen() used in writeToMemory()
        return serializedEigenSize(timestamps) + serializedEigenSize(data);
    }

    bool writeToMemory(void *memory, ssize_t size = -1) const override
    {
        return writeEigenPairToMemory(memory, size, timestamps, data);
    }

    bool toBytes(ByteVector &output) const override
    {
        BinaryStreamWriter stream(output);

        serializeEigen(stream, timestamps);
        serializeEigen(stream, data);

        return true;
    }

    static SignalBlockU16 fromMemory(const void *memory, size_t size)
    {
        SignalBlockU16 obj;
        BinaryStreamReader stream(memory, size);

        obj.timestamps = deserializeEigen<VectorXu64>(stream);
        obj.data = deserializeEigen<MatrixXu16>(stream);

        return obj;
    }
};

/**
 * @brief A block of 32-bit signed integer signal data with timestamps.
 */
struct SignalBlockI32 final : BaseDataType {
    SY_DEFINE_DATA_TYPE(SignalBlockI32)

    VectorXu64 timestamps;
    MatrixXi32 data;

    explicit SignalBlockI32(uint sampleCount = 60, uint channelCount = 1)
    {
        assert(channelCount > 0);
        timestamps.resize(sampleCount);
        data.resize(sampleCount, channelCount);
    }

    explicit SignalBlockI32(struct SignalBlockI16 &&src);
    explicit SignalBlockI32(struct SignalBlockU16 &&src);
    explicit SignalBlockI32(struct SignalBlockF32 &&src);

    [[nodiscard]] size_t length() const
    {
        return timestamps.size();
    }

    [[nodiscard]] size_t rows() const
    {
        return data.rows();
    }

    [[nodiscard]] size_t cols() const
    {
        return data.cols();
    }

    [[nodiscard]] ssize_t memorySize() const override
    {
        // exact serialized size, matching serializeEigen() used in writeToMemory()
        return serializedEigenSize(timestamps) + serializedEigenSize(data);
    }

    bool writeToMemory(void *memory, ssize_t size = -1) const override
    {
        return writeEigenPairToMemory(memory, size, timestamps, data);
    }

    bool toBytes(ByteVector &output) const override
    {
        BinaryStreamWriter stream(output);

        serializeEigen(stream, timestamps);
        serializeEigen(stream, data);

        return true;
    }

    static SignalBlockI32 fromMemory(const void *memory, size_t size)
    {
        SignalBlockI32 obj;
        BinaryStreamReader stream(memory, size);

        obj.timestamps = deserializeEigen<VectorXu64>(stream);
        obj.data = deserializeEigen<MatrixXi32>(stream);

        return obj;
    }
};

/**
 * @brief A block of 32-bit floating-point timestamped signal data.
 */
struct SignalBlockF32 final : BaseDataType {
    SY_DEFINE_DATA_TYPE(SignalBlockF32)

    VectorXu64 timestamps;
    MatrixXf data;

    explicit SignalBlockF32(uint sampleCount = 60, uint channelCount = 1)
    {
        assert(channelCount > 0);
        timestamps.resize(sampleCount);
        data.resize(sampleCount, channelCount);
    }

    explicit SignalBlockF32(const std::vector<float> &floatVec, uint timestamp)
    {
        timestamps.array() += timestamp;
        data.resize(1, floatVec.size());
        for (size_t i = 0; i < floatVec.size(); ++i)
            data(0, i) = floatVec[i];
    }

    explicit SignalBlockF32(struct SignalBlockI16 &&src);
    explicit SignalBlockF32(struct SignalBlockU16 &&src);
    explicit SignalBlockF32(struct SignalBlockI32 &&src);

    [[nodiscard]] size_t length() const
    {
        return timestamps.size();
    }

    [[nodiscard]] size_t rows() const
    {
        return data.rows();
    }

    [[nodiscard]] size_t cols() const
    {
        return data.cols();
    }

    [[nodiscard]] ssize_t memorySize() const override
    {
        // exact serialized size, matching serializeEigen() used in writeToMemory()
        return serializedEigenSize(timestamps) + serializedEigenSize(data);
    }

    bool writeToMemory(void *memory, ssize_t size = -1) const override
    {
        return writeEigenPairToMemory(memory, size, timestamps, data);
    }

    bool toBytes(ByteVector &output) const override
    {
        BinaryStreamWriter stream(output);

        serializeEigen(stream, timestamps);
        serializeEigen(stream, data);

        return true;
    }

    static SignalBlockF32 fromMemory(const void *memory, size_t size)
    {
        SignalBlockF32 obj;
        BinaryStreamReader stream(memory, size);

        obj.timestamps = deserializeEigen<VectorXu64>(stream);
        obj.data = deserializeEigen<MatrixXf>(stream);

        return obj;
    }
};

/**
 * @brief Compile-time list of all SignalBlock* types.
 *
 * Append a new signal block type here when adding it to the TypeId enum.
 * Code that works on signal blocks generically (writers, filters, type
 * selectors) iterates this list, so it needs no per-type changes.
 */
using SignalBlockTypeList = std::tuple<SignalBlockI16, SignalBlockU16, SignalBlockI32, SignalBlockF32>;

/**
 * @brief Compile-time list of all stream data types.
 *
 * Append a new (non-signal-block) type here when adding it to the TypeId enum.
 * Note that this list contains Frame, which is only forward-declared in this
 * header: code instantiating templates over the full list must also include
 * datactl/frametype.h.
 */
using StreamTypeList = decltype(std::tuple_cat(
    std::declval<std::tuple<ControlCommand, TableRow, Frame, LineCommand, LineReading>>(),
    std::declval<SignalBlockTypeList>()));

/**
 * @brief Call `fn(std::type_identity<T>{})` for every T in the type list @p List.
 *
 * The lambda must return bool: `true` to stop iterating (typically "I found
 * what I was looking for"), `false` to keep going.
 */
template<typename List, typename Fn>
constexpr bool forEachTypeIn(Fn &&fn)
{
    return [&]<size_t... Is>(std::index_sequence<Is...>) {
        return (fn(std::type_identity<std::tuple_element_t<Is, List>>{}) || ...);
    }(std::make_index_sequence<std::tuple_size_v<List>>{});
}

/**
 * @brief Call `fn(std::type_identity<T>{})` for every T in StreamTypeList.
 */
template<typename Fn>
constexpr bool forEachStreamType(Fn &&fn)
{
    return forEachTypeIn<StreamTypeList>(std::forward<Fn>(fn));
}

/**
 * @brief Call `fn(std::type_identity<T>{})` for every T in SignalBlockTypeList.
 */
template<typename Fn>
constexpr bool forEachSignalBlockType(Fn &&fn)
{
    return forEachTypeIn<SignalBlockTypeList>(std::forward<Fn>(fn));
}

/**
 * @brief Call `fn(std::type_identity<T>{})` for the type in @p List with the given ID.
 *
 * @return True if a type with this ID exists in the list (and fn was called), false otherwise.
 */
template<typename List, typename Fn>
constexpr bool withTypeIn(int typeId, Fn &&fn)
{
    return forEachTypeIn<List>([&](auto tag) {
        using T = typename decltype(tag)::type;
        if (T::staticTypeId() != typeId)
            return false;
        fn(tag);
        return true;
    });
}

/**
 * @brief Call `fn(static_cast<T &>(data))` with the concrete type of @p data, if it is in @p List.
 *
 * This lets code that only holds a BaseDataType reference (e.g. obtained via
 * VariantStreamSubscription::callIfNextVar) dispatch to a generic lambda.
 *
 * @return True if the type was found in the list (and fn was called), false otherwise.
 */
template<typename List, typename Fn>
bool visitDataIn(BaseDataType &data, Fn &&fn)
{
    return withTypeIn<List>(data.typeId(), [&](auto tag) {
        using T = typename decltype(tag)::type;
        fn(static_cast<T &>(data));
    });
}

/**
 * @brief Call `fn(std::type_identity<T>{})` for the signal block type with the given ID.
 */
template<typename Fn>
constexpr bool withSignalBlockType(int typeId, Fn &&fn)
{
    return withTypeIn<SignalBlockTypeList>(typeId, std::forward<Fn>(fn));
}

/**
 * @brief Call `fn(static_cast<T &>(data))` if @p data is a signal block, with T its concrete type.
 * @return True if @p data was a signal block (and fn was called), false otherwise.
 */
template<typename Fn>
bool visitSignalBlock(BaseDataType &data, Fn &&fn)
{
    return visitDataIn<SignalBlockTypeList>(data, std::forward<Fn>(fn));
}

/**
 * @brief Satisfied by every SignalBlock* type.
 *
 * A signal block carries a vector of per-sample timestamps and a row-major
 * Eigen matrix of samples (rows = samples, columns = channels).
 */
template<typename T>
concept SignalBlockType = std::derived_from<T, BaseDataType> && requires(T t) {
    { t.timestamps } -> std::same_as<VectorXu64 &>;
    typename std::remove_cvref_t<decltype(t.data)>::Scalar;
    { t.data.rows() };
    { t.data.cols() };
    { t.data.data() };
};

/**
 * @brief Scalar element type of a SignalBlock* type.
 */
template<SignalBlockType T>
using signal_block_scalar_t = typename std::remove_cvref_t<decltype(std::declval<T>().data)>::Scalar;

/**
 * @brief Human-readable name of an arithmetic scalar type, e.g. "Int16", "UInt16", "Float32".
 *
 * With @p abbreviated set, a short lowercase form is returned instead ("i16", "u16", "f32"),
 * which is suitable for port IDs and similar identifiers.
 */
template<typename Scalar>
    requires std::is_arithmetic_v<Scalar>
inline std::string scalarTypeName(bool abbreviated = false)
{
    std::string prefix;
    if constexpr (std::is_floating_point_v<Scalar>)
        prefix = abbreviated ? "f" : "Float";
    else if constexpr (std::is_signed_v<Scalar>)
        prefix = abbreviated ? "i" : "Int";
    else
        prefix = abbreviated ? "u" : "UInt";
    return prefix + std::to_string(sizeof(Scalar) * 8);
}

/**
 * @brief Helper function to register all meta types for stream data
 *
 * This function registers all types with the meta object system and also
 * creates a global map of all available stream types.
 */
void registerStreamMetaTypes();

/**
 * @brief Get a mapping of type names to their IDs.
 */
std::vector<std::pair<std::string, int>> streamTypeIdIndex();

/**
 * @brief Convert a numeric value to a string using Syntalos' default notation.
 *
 * This function converts arithmetic types to strings in a locale-independent way.
 * For floating-point types, it uses the "general" format (shortest representation).
 * Special values (NaN, infinity) are handled consistently across all types.
 */
template<typename T>
inline std::string numToString(T x)
    requires std::is_arithmetic_v<T>
{
    if constexpr (std::is_same_v<T, bool>) {
        return x ? "true" : "false";
    } else {
        // Handle floating-point special cases
        if constexpr (std::is_floating_point_v<T>) {
            if (std::isnan(x))
                return "nan";
            if (std::isinf(x))
                return std::signbit(x) ? "-inf" : "inf";
            if (x == 0.0)
                x = 0.0; // canonicalize -0 to +0
        }

        std::array<char, 128> buf{};
        std::to_chars_result result{};

        if constexpr (std::is_floating_point_v<T>) {
            result = std::to_chars(buf.data(), buf.data() + buf.size(), x, std::chars_format::general);
        } else {
            result = std::to_chars(buf.data(), buf.data() + buf.size(), x);
        }

        if (result.ec != std::errc{}) {
            assert(false);
            return "<<conversion error>>";
        }

        return {buf.data(), result.ptr};
    }
}

} // namespace Syntalos
