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

#include "edlstorage.h"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <fnmatch.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <utility>
#include <toml++/toml.h>

#include "edlutils.h"
#include "logging.h"
#include "monikers.h"

SY_DEFINE_LOG_CATEGORY(logEdl, "edl");

using namespace Syntalos;

static const std::string EDL_FORMAT_VERSION = "1";

/**
 * Check whether a file name is one of the files a unit's metadata is written to,
 * including the temporary files used while writing it.
 */
static bool isEdlMetadataFilename(const std::string &fname)
{
    for (const std::string_view metaFname : {"manifest.toml", "attributes.toml"}) {
        if (fname == metaFname)
            return true;
        // temporary files are "<name>.<writer>.tmp", or "<name>.tmp" from older versions
        if (fname.starts_with(metaFname) && fname.size() > metaFname.size() && fname[metaFname.size()] == '.'
            && fname.ends_with(".tmp"))
            return true;
    }
    return false;
}

/**
 * Flush a file or directory to disk.
 * Filesystems that can't do that are no error, there is nothing better we can do for them.
 */
static bool syncFd(int fd)
{
    if (::fsync(fd) == 0)
        return true;
    return errno == EINVAL || errno == ENOTSUP;
}

/**
 * Make changes to the entries of a directory permanent on disk.
 *
 * Not being able to open the directory says nothing about whether our data is on disk,
 * so only a failure to flush it is an error.
 */
static std::expected<void, std::string> syncDirectory(const fs::path &dir)
{
    const int dirFd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd < 0) {
        SY_LOG_WARNING(logEdl, "Unable to open '{}' to flush it to disk: {}", dir.string(), std::strerror(errno));
        return {};
    }

    const bool synced = syncFd(dirFd);
    const auto syncErrno = errno;
    ::close(dirFd);
    if (!synced)
        return std::unexpected(std::format("Unable to flush '{}' to disk: {}", dir.string(), std::strerror(syncErrno)));
    return {};
}

/**
 * Replace the contents of a file in one step, so it is never left empty or half-written.
 *
 * The new file is on disk once we are done, but its directory needs to be flushed with
 * syncDirectory() as well, so the new file also replaces the old one after a power loss.
 */
static std::expected<void, std::string> writeFileAtomic(const fs::path &fname, const std::string &data)
{
    // Every writer gets a temporary file of its own, different processes shouldn't save
    // the same unit, but in case they do, we should be resilient against that.
    static std::atomic_uint tmpCounter = 0;
    auto tmpFname = fname;
    tmpFname += std::format(".{}-{}.tmp", ::getpid(), tmpCounter++);

    const auto failWith = [&](int fd, int err) {
        if (fd >= 0)
            ::close(fd);
        std::error_code ec;
        fs::remove(tmpFname, ec);
        return std::unexpected(std::format("Unable to write '{}': {}", tmpFname.string(), std::strerror(err)));
    };

    const int fd = ::open(tmpFname.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0)
        return failWith(-1, errno);

    size_t written = 0;
    while (written < data.size()) {
        const auto r = ::write(fd, data.data() + written, data.size() - written);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return failWith(fd, errno);
        }
        written += static_cast<size_t>(r);
    }

    // the new contents must be on disk before they replace the old ones
    if (!syncFd(fd))
        return failWith(fd, errno);
    if (::close(fd) != 0)
        return failWith(-1, errno);

    std::error_code ec;
    fs::rename(tmpFname, fname, ec);
    if (ec) {
        std::error_code rmEc;
        fs::remove(tmpFname, rmEc);
        return std::unexpected(std::format("Unable to write '{}': {}", fname.string(), ec.message()));
    }

    return {};
}

/**
 * Collect the errors of saving several things, so one failure doesn't
 * keep anything else from being saved.
 */
static void collectSaveErrors(std::vector<std::string> &errors, const std::expected<void, std::string> &result)
{
    if (!result)
        errors.push_back(result.error());
}

static std::expected<void, std::string> makeSaveResultFromErrors(const std::vector<std::string> &errors)
{
    if (errors.empty())
        return {};

    std::string message;
    for (const auto &error : errors) {
        if (!message.empty())
            message += '\n';
        message += error;
    }
    return std::unexpected(message);
}

static std::string edlUnitStateToString(EDLUnitState state)
{
    switch (state) {
    case EDLUnitState::RECORDING:
        return "recording";
    case EDLUnitState::RECOVERED:
        return "recovered";
    default:
        return {};
    }
}

static std::optional<EDLUnitState> edlUnitStateFromString(const std::string &str)
{
    if (str.empty() || str == "complete")
        return EDLUnitState::COMPLETE;
    if (str == "recording")
        return EDLUnitState::RECORDING;
    if (str == "recovered")
        return EDLUnitState::RECOVERED;
    return std::nullopt;
}

/**
 * Make filenames multiplatform-safe and simpler.
 */
static std::string edlSanitizeFilename(const std::string &name)
{
    if (name.empty())
        return {};
    std::string tmp;
    tmp.reserve(name.size());
    // strip leading/trailing whitespace
    size_t start = 0, end = name.size();
    while (start < end && (name[start] == ' ' || name[start] == '\t'))
        ++start;
    while (end > start && (name[end - 1] == ' ' || name[end - 1] == '\t'))
        --end;
    for (size_t i = start; i < end; ++i) {
        const char c = name[i];
        if (c == '/' || c == '\\')
            tmp += '_';
        else if (c == ':')
            ; // strip colons
        else
            tmp += c;
    }
    if (tmp == "AUX")
        return "_AUX";
    return tmp;
}

/**
 * Turn a file name that was given to register data with into the name of a data part.
 *
 * Only the last component of a path is used, and it is made safe to use as a file name.
 * The name we list in the manifest is therefore exactly the name of the file that gets written.
 * Returns an empty string if no usable name is left.
 */
static std::string dataPartNameFromFilename(const std::string &fname)
{
    // a trailing separator would otherwise leave no name at all
    auto trimmed = fname;
    while (!trimmed.empty() && trimmed.back() == '/')
        trimmed.pop_back();

    auto name = edlSanitizeFilename(fs::path(trimmed).filename().string());
    if (name == "." || name == "..")
        return {};

    // data must never overwrite the metadata that describes it, or the other way around
    if (isEdlMetadataFilename(name))
        return {};
    return name;
}

/**
 * Check that a data part is located within its dataset, and bring its path into the form we save.
 *
 * Syntalos itself only writes plain filenames, but other tools may use paths into subdirectories
 * of the dataset, which we keep as they are. They must not point outside of the dataset though.
 * This validation function only looks at the path, as the data may not have been written yet.
 */
static std::expected<EDLDataPart, std::string> checkedDataPart(const EDLDataPart &part)
{
    const auto normPath = fs::path(part.filename).lexically_normal();
    if (normPath.empty() || normPath == ".")
        return std::unexpected("Path of a data part must not be empty.");
    if (normPath.is_absolute())
        return std::unexpected(std::format("Path of a data part must be relative: {}", part.filename));
    if (*normPath.begin() == "..")
        return std::unexpected(std::format("Data part must be within its dataset directory: {}", part.filename));

    auto result = part;
    // a trailing separator would leave an empty last component, which we do not want in a manifest
    result.filename = normPath.generic_string();
    while (result.filename.size() > 1 && result.filename.back() == '/')
        result.filename.pop_back();
    return result;
}

/**
 * Check all parts of a data file with checkedDataPart().
 */
static std::expected<EDLDataFile, std::string> checkedDataFile(const EDLDataFile &dataFile)
{
    auto result = dataFile;
    for (auto &part : result.parts) {
        auto checked = checkedDataPart(part);
        if (!checked)
            return std::unexpected(checked.error());
        part = std::move(*checked);
    }
    return result;
}

static toml::table createManifestFileSection(EDLDataFile &df)
{
    toml::table dataTab;

    // determine file type from extension if not already set
    if (df.fileType.empty() && !df.parts.empty()) {
        const fs::path p(df.parts.front().filename);
        const auto ext = p.extension().string();
        if (!ext.empty() && ext.front() == '.')
            df.fileType = ext.substr(1);
        // handle double extensions for compressed files
        const auto stem = p.stem();
        const auto stemExt = stem.extension().string();

        if (!stemExt.empty() && !ext.empty()) {
            const auto compressedExt = stemExt.substr(1) + "." + df.fileType;
            if (ext == ".zst" || ext == ".gz" || ext == ".xz")
                df.fileType = compressedExt;
        }
    }

    // guess MIME type, if we can
    if (df.mediaType.empty() && !df.parts.empty())
        df.mediaType = edl::guessContentType(df.parts.front().filename);

    if (!df.fileType.empty())
        dataTab.insert("file_type", df.fileType);
    if (!df.mediaType.empty())
        dataTab.insert("media_type", df.mediaType);
    if (!df.className.empty())
        dataTab.insert("class", df.className);
    if (!df.summary.empty())
        dataTab.insert("summary", df.summary);

    toml::array filePartsArr;
    for (size_t i = 0; i < df.parts.size(); ++i) {
        auto fpart = df.parts[i];
        if (fpart.index < 0)
            fpart.index = static_cast<int>(i);
        toml::table fpartTab;

        if (df.parts.size() > 1)
            fpartTab.insert("index", fpart.index);
        fpartTab.insert("fname", fpart.filename);

        filePartsArr.push_back(std::move(fpartTab));
    }

    dataTab.insert("parts", std::move(filePartsArr));
    return dataTab;
}

EdlDateTime Syntalos::edlCurrentDateTime()
{
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    return EdlDateTime{std::chrono::current_zone(), now};
}

// ============================================================
// EDLUnit
// ============================================================

class EDLUnit::Private
{
public:
    Private() = default;
    ~Private() = default;

    EDLUnitKind objectKind = EDLUnitKind::UNKNOWN;
    std::string formatVersion;
    EDLUnit *parent = nullptr;

    Uuid collectionId{};
    std::string collectionMoniker{};
    std::optional<EdlDateTime> timeCreated;
    std::string generatorId;
    std::vector<EDLAuthor> authors;

    std::string name;
    fs::path rootPath;

    std::optional<EDLDataFile> dataFile;
    std::vector<EDLDataFile> auxDataFiles;
    std::map<std::string, MetaValue> attrs;

    EDLUnitState state = EDLUnitState::COMPLETE;

    // set while a provisional snapshot of the unit is written
    bool provisional = false;

    // set for units read from disk
    bool loadedFromDisk = false;

    // set while the attributes file on disk is one this unit wrote or loaded
    bool ownsAttributesFile = false;
    EDLUnit::ScanPattern pendingDataScan;
    std::vector<EDLUnit::ScanPattern> pendingAuxDataScans;

    std::atomic_bool isDetached = false;
    mutable std::mutex mutex;
};

EDLUnit::EDLUnit(EDLUnitKind kind, EDLUnit *parent)
    : d(new EDLUnit::Private)
{
    d->objectKind = kind;
    d->formatVersion = EDL_FORMAT_VERSION;
    d->parent = parent;
}

EDLUnit::~EDLUnit() = default;

EDLUnitKind EDLUnit::objectKind() const
{
    return d->objectKind;
}

std::string EDLUnit::objectKindString() const
{
    switch (d->objectKind) {
    case EDLUnitKind::COLLECTION:
        return "collection";
    case EDLUnitKind::GROUP:
        return "group";
    case EDLUnitKind::DATASET:
        return "dataset";
    default:
        return {};
    }
}

EDLUnit *EDLUnit::parent() const
{
    return d->parent;
}

std::string EDLUnit::name() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    return d->name;
}

std::expected<void, std::string> EDLUnit::setName(const std::string &name)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    const auto oldPath = d->rootPath.empty() ? fs::path{} : (d->rootPath / d->name);
    const auto oldName = d->name;

    // we put some restrictions on how people can name objects,
    // as to not mess with the directory layout and to keep names
    // portable between operating systems
    d->name = edlSanitizeFilename(name);
    if (d->name.empty())
        d->name = edl::createRandomString(4);

    if (!oldPath.empty()) {
        const auto newPath = d->rootPath / d->name;
        if (fs::exists(oldPath) && oldPath != newPath) {
            std::error_code ec;
            fs::rename(oldPath, newPath, ec);
            if (ec) {
                d->name = oldName;
                return std::unexpected(
                    std::format(
                        "Unable to rename directory '{}' to '{}': {}",
                        oldPath.string(),
                        newPath.string(),
                        ec.message()));
            }
        }
    }

    return {};
}

std::optional<EdlDateTime> EDLUnit::timeCreated() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    return d->timeCreated;
}

void EDLUnit::setLoadedFromDisk()
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    d->loadedFromDisk = true;
    d->ownsAttributesFile = !d->attrs.empty();
}

void EDLUnit::setTimeCreated(const EdlDateTime &time)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    d->timeCreated = time;
}

Uuid EDLUnit::collectionId() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    return d->collectionId;
}

void EDLUnit::setCollectionId(const Uuid &uuid)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    d->collectionId = uuid;
}

EDLUnitState EDLUnit::state() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    return d->state;
}

void EDLUnit::setState(EDLUnitState state)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    d->state = state;
}

std::string EDLUnit::collectionShortTag() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    if (d->collectionId.isEmpty())
        return {};

    // we need to take from the right, because we use UUIDv7 and to get a varying tag
    // from the timestamp component, we would need the first 12+ chars
    const auto hex = d->collectionId.toHex();
    return hex.substr(hex.size() > 8 ? hex.size() - 8 : 0);
}

void EDLUnit::addAuthor(const EDLAuthor &author)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    d->authors.push_back(author);
}

std::vector<EDLAuthor> EDLUnit::authors() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    return d->authors;
}

void EDLUnit::setPath(const fs::path &path)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    d->name = path.filename().string();
    d->rootPath = path.parent_path();
}

fs::path EDLUnit::path() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    if (d->rootPath.empty())
        return {};
    return d->rootPath / d->name;
}

fs::path EDLUnit::rootPath() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    return d->rootPath;
}

void EDLUnit::setRootPath(const fs::path &root)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    d->rootPath = root;
}

std::map<std::string, MetaValue> EDLUnit::attributes() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    return d->attrs;
}

void EDLUnit::setAttributes(const std::map<std::string, MetaValue> &attributes)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    d->attrs = attributes;
}

void EDLUnit::insertAttribute(const std::string &key, const MetaValue &value)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    d->attrs.insert_or_assign(key, value);
}

bool EDLUnit::isDetached() const
{
    return d->isDetached;
}

void EDLUnit::setDetached(bool detached)
{
    d->isDetached = detached;
}

std::expected<void, std::string> EDLUnit::save()
{
    // a plain unit has nothing below it
    return saveSelf();
}

std::expected<void, std::string> EDLUnit::saveSelf()
{
    if (isDetached()) {
        if (!attributes().empty())
            SY_LOG_WARNING(
                logEdl,
                "Attributes of '{}' are not saved, as it is saved by another process.",
                path().string());
        return {};
    }
    if (rootPath().empty())
        return std::unexpected("Unable to save experiment data: No root directory is set.");

    return saveMetadataFiles();
}

std::expected<void, std::string> EDLUnit::validate(bool recursive)
{
    return {};
}

std::expected<void, std::string> EDLUnit::ensureParentSaved()
{
    if (rootPath().empty())
        return std::unexpected(std::format("Unable to save '{}': No root directory is set.", name()));

    // the units above us need to be on disk first, as nothing would find us otherwise
    if (const auto parentUnit = parent()) {
        if (auto r = parentUnit->ensureParentSaved(); !r)
            return r;
    }

    const auto manifestPath = path() / "manifest.toml";
    std::error_code ec;
    const auto status = fs::status(manifestPath, ec);
    if (status.type() == fs::file_type::regular)
        return {};
    if (status.type() != fs::file_type::not_found)
        return std::unexpected(std::format("'{}' is no valid metadata file.", manifestPath.string()));

    if (isDetached())
        return std::unexpected(
            std::format("'{}' is saved by another process, which did not save it yet.", path().string()));
    return EDLUnit::saveProvisional();
}

std::expected<void, std::string> EDLUnit::saveProvisional()
{
    if (isDetached())
        return {};
    if (rootPath().empty())
        return std::unexpected("Unable to save experiment data: No root directory is set.");

    {
        const std::lock_guard<std::mutex> lock(d->mutex);
        d->provisional = true;
    }
    auto r = saveMetadataFiles();
    {
        const std::lock_guard<std::mutex> lock(d->mutex);
        d->provisional = false;
    }
    return r;
}

void EDLUnit::setObjectKind(const EDLUnitKind &kind)
{
    d->objectKind = kind;
}

void EDLUnit::setParent(EDLUnit *parent)
{
    d->parent = parent;
}

void EDLUnit::setDataObjects(std::optional<EDLDataFile> dataFile, const std::vector<EDLDataFile> &auxDataFiles)
{
    d->dataFile = std::move(dataFile);
    d->auxDataFiles = auxDataFiles;
}

void EDLUnit::setPendingScanPatterns(const ScanPattern &dataPattern, const std::vector<ScanPattern> &auxDataPatterns)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    d->pendingDataScan = dataPattern;
    d->pendingAuxDataScans = auxDataPatterns;
}

std::string EDLUnit::serializeManifest()
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    toml::table document;

    // default creation time is now, with second-resolution
    const auto timeCreated = d->timeCreated.has_value() ? *d->timeCreated : edlCurrentDateTime();
    if (!d->provisional && !d->loadedFromDisk) {
        // A provisional snapshot is written when the recording starts, and must not
        // decide on the creation time that the final metadata will carry.
        // Existing data never gets a creation time that we made up.
        d->timeCreated = timeCreated;
    }

    document.insert("format_version", d->formatVersion);
    document.insert("type", objectKindString());
    document.insert("time_created", edl::toToml(timeCreated));

    // a provisional snapshot always describes data that is still being recorded
    const auto state = d->provisional ? EDLUnitState::RECORDING : d->state;
    if (state != EDLUnitState::COMPLETE)
        document.insert("state", edlUnitStateToString(state));

    if (!d->collectionId.isEmpty())
        document.insert("collection_id", d->collectionId.toHex());
    if (!d->collectionMoniker.empty())
        document.insert("collection_moniker", d->collectionMoniker);
    if (!d->generatorId.empty())
        document.insert("generator", d->generatorId);

    if (!d->authors.empty()) {
        toml::array authorsArr;
        for (const auto &author : d->authors) {
            toml::table authorTab;
            authorTab.insert("name", author.name);
            if (!author.email.empty())
                authorTab.insert("email", author.email);
            for (const auto &[k, v] : author.values)
                authorTab.insert(k, v);
            authorsArr.push_back(std::move(authorTab));
        }
        document.insert("authors", std::move(authorsArr));
    }

    // files that we will only find by scanning for them once all data is written
    const auto createScanPatternSection = [](const ScanPattern &scan) {
        toml::table dataTab;
        if (!scan.second.empty())
            dataTab.insert("summary", scan.second);
        dataTab.insert("scan_pattern", scan.first);
        return dataTab;
    };
    const bool haveDataScan = d->provisional && !d->pendingDataScan.first.empty();
    const bool haveAuxDataScans = d->provisional && !d->pendingAuxDataScans.empty();

    if (haveDataScan) {
        document.insert("data", createScanPatternSection(d->pendingDataScan));
    } else if (d->dataFile.has_value() && !d->dataFile->parts.empty()) {
        auto dataTab = createManifestFileSection(d->dataFile.value());
        document.insert("data", std::move(dataTab));
    }

    // register auxiliary data files (metadata or extra data accompanying the main data files)
    if (!d->auxDataFiles.empty() || haveAuxDataScans) {
        toml::array auxDataArr;
        for (auto &adf : d->auxDataFiles) {
            if (adf.parts.empty())
                continue;
            auto dataTab = createManifestFileSection(adf);
            auxDataArr.push_back(dataTab);
        }
        if (haveAuxDataScans) {
            for (const auto &scan : d->pendingAuxDataScans)
                auxDataArr.push_back(createScanPatternSection(scan));
        }
        document.insert("data_aux", std::move(auxDataArr));
    }

    // serialize manifest data to TOML
    std::stringstream strData;
    strData << document << "\n";
    return strData.str();
}

std::string EDLUnit::serializeAttributes()
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    // no user-defined attributes means the document is empty
    if (d->attrs.empty())
        return {};

    // serialize user attributes to TOML
    const auto document = edl::toTomlTable(d->attrs);
    std::stringstream strData;
    strData << document << "\n";
    return strData.str();
}

std::expected<void, std::string> EDLUnit::saveMetadataFiles()
{
    // ensure that our parent directories and metadata exist before attempting to save metadata
    if (const auto parentUnit = parent()) {
        if (auto r = parentUnit->ensureParentSaved(); !r)
            return std::unexpected(std::format("Unable to save '{}': {}", name(), r.error()));
    }

    std::vector<std::string> errors;
    collectSaveErrors(errors, saveManifest());
    collectSaveErrors(errors, saveAttributes());

    // flushing the directory once makes the changes to both files permanent
    collectSaveErrors(errors, syncDirectory(path()));
    return makeSaveResultFromErrors(errors);
}

std::expected<void, std::string> EDLUnit::saveManifest()
{
    {
        const std::lock_guard<std::mutex> lock(d->mutex);
        if (d->loadedFromDisk && !d->timeCreated.has_value())
            return std::unexpected(
                std::format(
                    "Unit '{}' was loaded without a creation time, which needs to be set before it can be saved.",
                    d->name));
    }

    const auto p = path();
    std::error_code ec;
    fs::create_directories(p, ec);
    if (ec)
        return std::unexpected(std::format("Unable to create EDL directory '{}': {}", p.string(), ec.message()));

    return writeFileAtomic(p / "manifest.toml", serializeManifest());
}

std::expected<void, std::string> EDLUnit::saveAttributes()
{
    const auto attrStr = serializeAttributes();
    const auto p = path();

    // Without attributes there is no attributes file, so one we wrote earlier must not stay behind.
    // A file we never wrote may belong to another process that saves this unit as well though.
    if (attrStr.empty()) {
        {
            const std::lock_guard<std::mutex> lock(d->mutex);
            if (!d->ownsAttributesFile)
                return {};
        }
        std::error_code ec;
        fs::remove(p / "attributes.toml", ec);
        if (ec)
            return std::unexpected(
                std::format("Unable to remove outdated attributes in '{}': {}", p.string(), ec.message()));

        const std::lock_guard<std::mutex> lock(d->mutex);
        d->ownsAttributesFile = false;
        return {};
    }

    std::error_code ec;
    fs::create_directories(p, ec);
    if (ec)
        return std::unexpected(std::format("Unable to create EDL directory '{}': {}", p.string(), ec.message()));

    auto r = writeFileAtomic(p / "attributes.toml", attrStr);
    if (r) {
        const std::lock_guard<std::mutex> lock(d->mutex);
        d->ownsAttributesFile = true;
    }
    return r;
}

std::string EDLUnit::generatorId() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    return d->generatorId;
}

void EDLUnit::setGeneratorId(const std::string &idString)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    d->generatorId = idString;
}

void EDLUnit::setCollectionMoniker(const std::string &moniker)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    d->collectionMoniker = moniker;
}

std::string EDLUnit::collectionMoniker() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    return d->collectionMoniker;
}

// ============================================================
// EDLDataset
// ============================================================

class EDLDataset::Private
{
public:
    Private() = default;
    ~Private() = default;

    /**
     * An auxiliary data file, with the key that groups its parts while they are added.
     * The key is never saved.
     */
    struct AuxFile {
        std::string key;
        EDLDataFile file;
    };

    std::vector<EDLDataFile> auxFileList() const
    {
        std::vector<EDLDataFile> result;
        result.reserve(auxFiles.size());
        for (const auto &aux : auxFiles)
            result.push_back(aux.file);
        return result;
    }

    std::vector<AuxFile>::iterator findAuxFile(const std::string &key)
    {
        return std::ranges::find(auxFiles, key, &AuxFile::key);
    }

    EDLDataFile dataFile;
    std::vector<AuxFile> auxFiles;

    std::pair<std::string, EDLDataFile> dataScanPattern;
    std::map<std::string, EDLDataFile> auxDataScanPatterns;

    mutable std::mutex mutex;
};

EDLDataset::EDLDataset(EDLGroup *parent)
    : EDLUnit(EDLUnitKind::DATASET, parent),
      d(new EDLDataset::Private)
{
}

EDLDataset::EDLDataset(const std::string &name, EDLGroup *parent)
    : EDLUnit(EDLUnitKind::DATASET, parent),
      d(new EDLDataset::Private)
{
    (void)EDLDataset::setName(name); // new object, no path set yet - cannot fail
}

EDLDataset::~EDLDataset() = default;

std::vector<EDLDataFile> EDLDataset::_locked_resolveScanPatterns(std::vector<std::string> &errors)
{
    // Caller must hold d->mutex.
    // Check if we have to scan for generated files.
    // this is *really* ugly, so hopefully this is just a temporary aid
    // to help modules (especially ones where we don't easily control the data generation)
    // to use the EDL scheme.
    // we protect against badly written modules by not having them accidentally register
    // a file more than once, so files that are registered explicitly, or were already found
    // by another pattern, are never added again by a scan.
    std::set<std::string> claimedFiles;
    for (const auto &aux : d->auxFiles) {
        for (const auto &part : aux.file.parts)
            claimedFiles.insert(part.filename);
    }
    if (d->dataScanPattern.first.empty()) {
        for (const auto &part : d->dataFile.parts)
            claimedFiles.insert(part.filename);
    }

    std::vector<EDLDataFile> foundAuxFiles;
    for (const auto &[pattern, adf] : d->auxDataScanPatterns) {
        const auto maybeFiles = findFilesByPattern(pattern);
        if (!maybeFiles) {
            errors.push_back(maybeFiles.error());
            continue;
        }
        const auto &files = *maybeFiles;
        if (files.empty()) {
            SY_LOG_WARNING(
                logEdl,
                "Dataset '{}' expected aux data matching pattern `{}`, but nothing was found.",
                name(),
                pattern);
            continue;
        }

        EDLDataFile afile;
        afile.summary = adf.summary;
        for (const auto &file : files) {
            if (!claimedFiles.insert(file).second)
                continue;
            EDLDataPart part(file);
            part.index = static_cast<int>(afile.parts.size());
            afile.parts.push_back(part);
        }
        if (!afile.parts.empty())
            foundAuxFiles.push_back(std::move(afile));
    }

    if (!d->dataScanPattern.first.empty()) {
        // the data file keeps its parts from an earlier scan if we can't look for files now
        const auto maybeFiles = findFilesByPattern(d->dataScanPattern.first);
        if (!maybeFiles) {
            errors.push_back(maybeFiles.error());
        } else if (maybeFiles->empty()) {
            d->dataFile.parts.clear();
            SY_LOG_WARNING(
                logEdl,
                "Dataset '{}' expected data matching pattern `{}`, but nothing was found.",
                name(),
                d->dataScanPattern.first);
        } else {
            d->dataFile.parts.clear();
            for (const auto &file : *maybeFiles) {
                if (claimedFiles.contains(file))
                    continue;
                EDLDataPart part(file);
                d->dataFile.parts.push_back(part);
            }
            d->dataFile.summary = d->dataScanPattern.second.summary;
        }
    }

    return foundAuxFiles;
}

std::expected<void, std::string> EDLDataset::saveSelf()
{
    if (rootPath().empty())
        return std::unexpected("Unable to save dataset: No root directory is set.");

    std::vector<std::string> errors;
    {
        const std::lock_guard<std::mutex> lock(d->mutex);

        // files found by scanning are only listed in the manifest, so the patterns stay
        // in place in case data is added and the dataset is saved again
        auto foundAuxFiles = _locked_resolveScanPatterns(errors);
        auto auxFiles = d->auxFileList();
        std::ranges::move(foundAuxFiles, std::back_inserter(auxFiles));
        setDataObjects(d->dataFile, auxFiles);
    }

    collectSaveErrors(errors, saveMetadataFiles());
    return makeSaveResultFromErrors(errors);
}

std::expected<void, std::string> EDLDataset::saveProvisional()
{
    if (rootPath().empty())
        return std::unexpected("Unable to save dataset: No root directory is set.");

    {
        const std::lock_guard<std::mutex> lock(d->mutex);

        // Files that are found by a scan pattern may not exist yet, or more of them may
        // appear later. We therefore store the patterns, and do not resolve them.
        std::vector<ScanPattern> auxScans;
        auxScans.reserve(d->auxDataScanPatterns.size());
        for (const auto &[pattern, adf] : d->auxDataScanPatterns)
            auxScans.emplace_back(pattern, adf.summary);

        const bool haveDataScan = !d->dataScanPattern.first.empty();
        setDataObjects(haveDataScan ? std::nullopt : std::optional<EDLDataFile>(d->dataFile), d->auxFileList());
        setPendingScanPatterns(
            haveDataScan ? ScanPattern(d->dataScanPattern.first, d->dataScanPattern.second.summary) : ScanPattern{},
            auxScans);
    }

    return EDLUnit::saveProvisional();
}

std::expected<void, std::string> EDLDataset::setDataFile(const EDLDataFile &dataFile)
{
    auto checked = checkedDataFile(dataFile);
    if (!checked)
        return std::unexpected(std::format("Invalid data for dataset '{}': {}", name(), checked.error()));

    const std::lock_guard<std::mutex> lock(d->mutex);
    d->dataFile = std::move(*checked);
    return {};
}

std::vector<EDLDataFile> EDLDataset::auxDataFiles() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    return d->auxFileList();
}

std::expected<void, std::string> EDLDataset::setAuxDataFiles(const std::vector<EDLDataFile> &auxFiles)
{
    std::vector<Private::AuxFile> checkedAuxFiles;
    checkedAuxFiles.reserve(auxFiles.size());
    for (const auto &adf : auxFiles) {
        auto checked = checkedDataFile(adf);
        if (!checked)
            return std::unexpected(std::format("Invalid auxiliary data for dataset '{}': {}", name(), checked.error()));
        const auto key = checked->parts.empty() ? std::string{} : checked->parts.front().filename;
        checkedAuxFiles.push_back({key, std::move(*checked)});
    }

    const std::lock_guard<std::mutex> lock(d->mutex);
    d->auxFiles = std::move(checkedAuxFiles);
    return {};
}

std::pair<std::string, std::string> EDLDataset::dataScanPattern() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    return {d->dataScanPattern.first, d->dataScanPattern.second.summary};
}

std::map<std::string, std::string> EDLDataset::auxDataScanPatterns() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    std::map<std::string, std::string> result;
    for (const auto &[pattern, adf] : d->auxDataScanPatterns)
        result[pattern] = adf.summary;
    return result;
}

std::expected<void, std::string> EDLDataset::resolveScanPatterns()
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    std::vector<std::string> errors;
    for (auto &adf : _locked_resolveScanPatterns(errors))
        d->auxFiles.push_back({adf.parts.front().filename, std::move(adf)});

    // if we couldn't look for all files, the patterns stay, so they can be resolved later
    if (!errors.empty())
        return makeSaveResultFromErrors(errors);

    d->dataScanPattern.first.clear();
    d->dataScanPattern.second = EDLDataFile();
    d->auxDataScanPatterns.clear();
    return {};
}

bool EDLDataset::isEmpty() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    return d->dataFile.parts.empty() && d->auxFiles.empty() && d->dataScanPattern.first.empty()
           && d->auxDataScanPatterns.empty();
}

fs::path EDLDataset::setDataFile(const std::string &fname, const std::string &summary)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    d->dataFile.parts.clear();
    d->dataFile.summary = summary;

    // we never lose data just because it was given a name we can't use
    auto baseName = dataPartNameFromFilename(fname);
    if (baseName.empty()) {
        baseName = "data";
        SY_LOG_WARNING(logEdl, "Dataset '{}' can't use '{}' as data file name, using '{}'.", name(), fname, baseName);
    }
    EDLDataPart part(baseName);
    d->dataFile.parts.push_back(part);

    // resolve absolute path
    const auto p = path();
    if (p.empty())
        return fs::path{};
    std::error_code ec;
    fs::create_directories(p, ec);
    if (ec)
        SY_LOG_WARNING(logEdl, "Unable to create EDL directory '{}': {}", p.string(), ec.message());
    return p / baseName;
}

fs::path EDLDataset::addDataFilePart(const std::string &fname, int index)
{
    const std::lock_guard<std::mutex> lock(d->mutex);

    // we never lose data just because it was given a name we can't use
    auto baseName = dataPartNameFromFilename(fname);
    if (baseName.empty()) {
        // the replacement name must not be the name of another part
        auto number = index >= 0 ? index : static_cast<int>(d->dataFile.parts.size());
        do {
            baseName = std::format("data-{}", number++);
        } while (std::ranges::contains(d->dataFile.parts, baseName, &EDLDataPart::filename));
        SY_LOG_WARNING(logEdl, "Dataset '{}' can't use '{}' as data file name, using '{}'.", name(), fname, baseName);
    }
    EDLDataPart part(baseName);
    part.index = index;
    d->dataFile.parts.push_back(part);

    const auto p = path();
    if (p.empty())
        return fs::path{};
    std::error_code ec;
    fs::create_directories(p, ec);
    if (ec)
        SY_LOG_WARNING(logEdl, "Unable to create EDL directory '{}': {}", p.string(), ec.message());
    return p / baseName;
}

EDLDataFile EDLDataset::dataFile() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    return d->dataFile;
}

std::expected<fs::path, std::string> EDLDataset::addAuxDataFile(
    const std::string &fname,
    const std::string &summary,
    const std::string &key)
{
    const auto baseName = dataPartNameFromFilename(fname);
    if (baseName.empty())
        return std::unexpected(std::format("'{}' can not be used as name of an auxiliary data file.", fname));

    const std::lock_guard<std::mutex> lock(d->mutex);
    const auto actualKey = key.empty() ? baseName : key;

    EDLDataFile adf;
    adf.summary = summary;
    adf.parts.emplace_back(baseName);

    // registering a file with the same key again replaces its entry
    const auto it = d->findAuxFile(actualKey);
    if (it == d->auxFiles.end())
        d->auxFiles.push_back({actualKey, std::move(adf)});
    else
        it->file = std::move(adf);

    const auto p = path();
    if (p.empty())
        return fs::path{};
    std::error_code ec;
    fs::create_directories(p, ec);
    if (ec)
        return std::unexpected(std::format("Unable to create EDL directory '{}': {}", p.string(), ec.message()));
    return p / baseName;
}

std::expected<fs::path, std::string> EDLDataset::addAuxDataFilePart(
    const std::string &fname,
    const std::string &key,
    int index)
{
    const auto baseName = dataPartNameFromFilename(fname);
    if (baseName.empty())
        return std::unexpected(std::format("'{}' can not be used as name of an auxiliary data file.", fname));

    const std::lock_guard<std::mutex> lock(d->mutex);
    const auto actualKey = key.empty() ? baseName : key;

    EDLDataPart part(baseName);
    part.index = index;
    auto it = d->findAuxFile(actualKey);
    if (it == d->auxFiles.end())
        it = d->auxFiles.insert(d->auxFiles.end(), {actualKey, EDLDataFile()});
    it->file.parts.push_back(part);

    const auto p = path();
    if (p.empty())
        return fs::path{};
    std::error_code ec;
    fs::create_directories(p, ec);
    if (ec)
        return std::unexpected(std::format("Unable to create EDL directory '{}': {}", p.string(), ec.message()));
    return p / baseName;
}

void EDLDataset::setDataScanPattern(const std::string &wildcard, const std::string &summary)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    EDLDataFile df;
    df.summary = summary;
    d->dataScanPattern = {wildcard, df};
}

void EDLDataset::addAuxDataScanPattern(const std::string &wildcard, const std::string &summary)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    EDLDataFile adf;
    adf.summary = summary;
    d->auxDataScanPatterns[wildcard] = adf;
}

fs::path EDLDataset::pathForDataBasename(const std::string &baseName)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    auto bname = dataPartNameFromFilename(baseName);
    if (bname.empty())
        bname = "data";

    const auto p = path();
    if (p.empty())
        return fs::path{};
    std::error_code ec;
    fs::create_directories(p, ec);
    if (ec)
        SY_LOG_WARNING(logEdl, "Unable to create EDL directory '{}': {}", p.string(), ec.message());
    return p / bname;
}

fs::path EDLDataset::pathForDataPart(const EDLDataPart &dpart)
{
    return path() / dpart.filename;
}

std::expected<std::vector<std::string>, std::string> EDLDataset::findFilesByPattern(const std::string &wildcard) const
{
    // Called with d->mutex already held, or internally. Never acquires the dataset mutex itself here.
    const auto p = path();
    if (p.empty())
        return std::vector<std::string>{};

    // without a directory there is no data
    std::error_code ec;
    const auto status = fs::status(p, ec);
    if (status.type() == fs::file_type::not_found)
        return std::vector<std::string>{};
    if (ec)
        return std::unexpected(std::format("Unable to look for data of dataset '{}': {}", name(), ec.message()));
    if (!fs::is_directory(status))
        return std::vector<std::string>{};

    std::vector<std::string> files;
    for (auto it = fs::directory_iterator(p, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::error_code entryEc;
        if (!it->is_regular_file(entryEc))
            continue;
        const auto fname = it->path().filename().string();
        // the metadata of the dataset itself is never part of its data
        if (isEdlMetadataFilename(fname))
            continue;
        if (::fnmatch(wildcard.c_str(), fname.c_str(), 0) == 0)
            files.push_back(fname);
    }
    if (ec)
        return std::unexpected(std::format("Unable to look for data of dataset '{}': {}", name(), ec.message()));

    edl::naturalNumListSort(files);
    return files;
}

// ============================================================
// EDLGroup
// ============================================================

class EDLGroup::Private
{
public:
    Private() = default;
    ~Private() = default;

    std::vector<std::shared_ptr<EDLUnit>> children;
    mutable std::mutex mutex;
};

EDLGroup::EDLGroup(EDLGroup *parent)
    : EDLUnit(EDLUnitKind::GROUP, parent),
      d(new EDLGroup::Private)
{
}

EDLGroup::EDLGroup(const std::string &name, EDLGroup *parent)
    : EDLUnit(EDLUnitKind::GROUP, parent),
      d(new EDLGroup::Private)
{
    (void)EDLGroup::setName(name); // new object, no path yet - cannot fail
}

EDLGroup::~EDLGroup() = default;

std::expected<void, std::string> EDLGroup::setName(const std::string &name)
{
    {
        const std::lock_guard<std::mutex> lock(d->mutex);
        auto r = EDLUnit::setName(name);
        if (!r)
            return r;
        // propagate new path to all children
        const auto p = path();
        for (auto &node : d->children)
            node->setRootPath(p);
    }
    return {};
}

void EDLGroup::setRootPath(const fs::path &root)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    EDLUnit::setRootPath(root);
    // propagate path change through the hierarchy
    const auto p = path();
    for (auto &node : d->children)
        node->setRootPath(p);
}

void EDLGroup::setCollectionId(const Uuid &uuid)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    EDLUnit::setCollectionId(uuid);

    // propagate collection UUID through the DAG
    for (auto &node : d->children)
        node->setCollectionId(uuid);
}

std::vector<std::shared_ptr<EDLUnit>> EDLGroup::children() const
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    return d->children;
}

void EDLGroup::addChild(const std::shared_ptr<EDLUnit> &edlObj)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    _locked_addChild(edlObj);
}

void EDLGroup::_locked_addChild(const std::shared_ptr<EDLUnit> &edlObj)
{
    // Caller must hold d->mutex
    edlObj->setParent(this);
    edlObj->setRootPath(path());
    edlObj->setCollectionId(collectionId());
    d->children.push_back(edlObj);
}

std::expected<std::shared_ptr<EDLGroup>, std::string> EDLGroup::groupByName(const std::string &name, EDLCreateFlag flag)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    for (auto &node : d->children) {
        if (node->name() != name)
            continue;
        if (!std::dynamic_pointer_cast<EDLGroup>(node))
            return std::unexpected(
                std::format("A dataset named '{}' already exists in group '{}'.", name, this->name()));
        if (flag == EDLCreateFlag::MUST_CREATE)
            return std::unexpected(std::format("Group '{}' already exists in group '{}'.", name, this->name()));
        return std::dynamic_pointer_cast<EDLGroup>(node);
    }
    if (flag == EDLCreateFlag::OPEN_ONLY)
        return std::unexpected(std::format("Group '{}' not found in group '{}'.", name, this->name()));

    auto eg = std::make_shared<EDLGroup>(name);
    _locked_addChild(eg);
    return eg;
}

std::expected<std::shared_ptr<EDLDataset>, std::string> EDLGroup::datasetByName(
    const std::string &name,
    EDLCreateFlag flag)
{
    const std::lock_guard<std::mutex> lock(d->mutex);
    for (auto &node : d->children) {
        if (node->name() != name)
            continue;
        if (!std::dynamic_pointer_cast<EDLDataset>(node))
            return std::unexpected(std::format("A group named '{}' already exists in group '{}'.", name, this->name()));
        if (flag == EDLCreateFlag::MUST_CREATE)
            return std::unexpected(std::format("Dataset '{}' already exists in group '{}'.", name, this->name()));
        return std::dynamic_pointer_cast<EDLDataset>(node);
    }
    if (flag == EDLCreateFlag::OPEN_ONLY)
        return std::unexpected(std::format("Dataset '{}' not found in group '{}'.", name, this->name()));

    auto ds = std::make_shared<EDLDataset>(name);
    _locked_addChild(ds);
    return ds;
}

std::vector<std::string> EDLGroup::saveChildren(bool provisional)
{
    // copy children snapshot to avoid holding lock during child saves
    std::vector<std::shared_ptr<EDLUnit>> snap;
    {
        const std::lock_guard<std::mutex> lock(d->mutex);
        snap = d->children;
    }

    // we save as much as we can, a unit that fails to save must not keep any other unit from being saved
    std::vector<std::string> errors;
    std::set<std::string> seenNames;
    for (const auto &obj : snap) {
        const bool nameIsUnique = seenNames.insert(obj->name()).second;

        // The metadata of a group that another process saves is not ours to write,
        // but the group may also hold units that we save.
        if (obj->isDetached()) {
            if (const auto group = std::dynamic_pointer_cast<EDLGroup>(obj))
                std::ranges::move(group->saveChildren(provisional), std::back_inserter(errors));
            continue;
        }

        if (obj->parent() != this) {
            if (provisional)
                continue;
            SY_LOG_WARNING(
                logEdl,
                "Unlinking EDL child '{}' that doesn't believe '{}' is its parent.",
                obj->name(),
                name());
            const std::lock_guard<std::mutex> lock(d->mutex);
            d->children.erase(std::find(d->children.begin(), d->children.end(), obj));
            continue;
        }

        // units with the same name would overwrite each other's metadata
        if (!nameIsUnique) {
            errors.push_back(
                std::format("Not saving '{}' in group '{}', another unit has the same name.", obj->name(), name()));
            continue;
        }

        if (auto r = provisional ? obj->saveProvisional() : obj->save(); !r)
            errors.push_back(std::format("Saving of '{}' failed: {}", obj->name(), r.error()));
    }

    return errors;
}

std::expected<void, std::string> EDLGroup::save()
{
    // check if we even have a directory to save this data
    if (rootPath().empty())
        return std::unexpected("Unable to save experiment data: No root directory is set.");

    // we save ourselves first, so the units below us can be found as soon as they are saved
    std::vector<std::string> errors;
    collectSaveErrors(errors, saveSelf());
    std::ranges::move(saveChildren(false), std::back_inserter(errors));
    return makeSaveResultFromErrors(errors);
}

std::expected<void, std::string> EDLGroup::saveProvisional()
{
    if (rootPath().empty())
        return std::unexpected("Unable to save experiment data: No root directory is set.");

    std::vector<std::string> errors;
    collectSaveErrors(errors, EDLUnit::saveProvisional());
    std::ranges::move(saveChildren(true), std::back_inserter(errors));
    return makeSaveResultFromErrors(errors);
}

std::expected<void, std::string> EDLGroup::validate(bool recursive)
{
    if (rootPath().empty())
        return std::unexpected(std::format("Group '{}' is missing a root path.", name()));

    std::vector<std::shared_ptr<EDLUnit>> snap;
    {
        const std::lock_guard<std::mutex> lock(d->mutex);
        snap = d->children;
    }

    std::set<std::string> seenNames;
    for (const auto &obj : snap) {
        const auto childName = obj->name();
        if (!seenNames.insert(childName).second)
            return std::unexpected(std::format("Duplicate child name '{}' in group '{}'.", childName, name()));

        // units another process saves are not ours to check, but a group of it may hold units we save
        if (obj->isDetached() && !std::dynamic_pointer_cast<EDLGroup>(obj))
            continue;

        // recursively validate child nodes
        if (recursive) {
            auto r = obj->validate(true);
            if (!r)
                return r;
        }
    }

    return {};
}

// ============================================================
// EDLCollection
// ============================================================

class EDLCollection::Private
{
public:
    Private() = default;
    ~Private() = default;
};

EDLCollection::EDLCollection(const std::string &name, const Uuid &uuid)
    : EDLGroup(nullptr),
      d(new EDLCollection::Private)
{
    setObjectKind(EDLUnitKind::COLLECTION);
    setParent(nullptr);
    if (!name.empty()) {
        (void)EDLGroup::setName(name); // new collection, no path yet - cannot fail
        insertAttribute("collection_name", MetaValue{name});
    }

    // a collection must have a unique ID to identify all nodes that belong to it
    EDLGroup::setCollectionId(uuid.isEmpty() ? newUuid7() : uuid);
}

EDLCollection::~EDLCollection() = default;

std::string EDLCollection::generatorId() const
{
    return EDLUnit::generatorId();
}

void EDLCollection::setGeneratorId(const std::string &idString)
{
    EDLUnit::setGeneratorId(idString);
}

std::string EDLCollection::collectionMoniker() const
{
    return EDLUnit::collectionMoniker();
}

void EDLCollection::setCollectionHasMoniker(bool useMoniker)
{
    if (!useMoniker) {
        setCollectionMoniker({});
        return;
    }

    setCollectionMoniker(makeMonikerForUuid(collectionId()));
}

// ============================================================
// Loading EDL trees from disk
// ============================================================

/**
 * Find out what kind of file a path points to, without throwing exceptions.
 * A path that does not exist is no error, but returns file_type::not_found.
 */
static std::expected<fs::file_type, std::string> fileTypeOf(const fs::path &path, bool followSymlinks = true)
{
    std::error_code ec;
    const auto status = followSymlinks ? fs::status(path, ec) : fs::symlink_status(path, ec);
    if (status.type() == fs::file_type::not_found)
        return fs::file_type::not_found;
    if (ec)
        return std::unexpected(std::format("Unable to access '{}': {}", path.string(), ec.message()));
    return status.type();
}

/**
 * Find out what kind of file a metadata file is.
 * Unlike a file that is simply missing, a link to a missing file is an error.
 */
static std::expected<fs::file_type, std::string> metadataFileTypeOf(const fs::path &path)
{
    const auto type = fileTypeOf(path);
    if (!type || *type != fs::file_type::not_found)
        return type;
    const auto linkType = fileTypeOf(path, false);
    if (linkType && *linkType == fs::file_type::symlink)
        return std::unexpected(std::format("'{}' is a broken symbolic link.", path.string()));
    return linkType;
}

static std::expected<toml::table, std::string> parseToml(const fs::path &fname)
{
    try {
        return toml::parse_file(fname.string());
    } catch (const toml::parse_error &e) {
        return std::unexpected(std::format("Unable to parse '{}': {}", fname.string(), e.description()));
    }
}

/**
 * Read an optional string value from a TOML table.
 * A missing value is returned as empty string, a value of any other type is an error.
 */
static std::expected<std::string, std::string> readTomlString(
    const toml::table &tab,
    std::string_view key,
    const fs::path &dir)
{
    const auto node = tab.get(key);
    if (node == nullptr)
        return std::string{};
    if (const auto str = node->as_string())
        return str->get();
    return std::unexpected(std::format("Value '{}' in the metadata of '{}' is not a string.", key, dir.string()));
}

static std::expected<EDLUnitKind, std::string> readUnitKind(const toml::table &mf, const fs::path &dir)
{
    const auto formatVersion = readTomlString(mf, "format_version", dir);
    if (!formatVersion)
        return std::unexpected(formatVersion.error());
    if (formatVersion->empty())
        return std::unexpected(
            std::format("Unit '{}' has no EDL format version, its manifest may be empty or damaged.", dir.string()));
    if (*formatVersion != EDL_FORMAT_VERSION)
        return std::unexpected(
            std::format("Unit '{}' has unsupported EDL format version '{}'.", dir.string(), *formatVersion));

    const auto kindStr = readTomlString(mf, "type", dir);
    if (!kindStr)
        return std::unexpected(kindStr.error());
    if (kindStr->empty())
        return std::unexpected(std::format("Unit '{}' has no type.", dir.string()));
    if (*kindStr == "collection")
        return EDLUnitKind::COLLECTION;
    if (*kindStr == "group")
        return EDLUnitKind::GROUP;
    if (*kindStr == "dataset")
        return EDLUnitKind::DATASET;
    return std::unexpected(std::format("Unit '{}' has unknown type '{}'.", dir.string(), *kindStr));
}

/**
 * Parse the manifest of a unit from its directory, and check that it describes this kind of unit.
 */
static std::expected<toml::table, std::string> readUnitManifest(const EDLUnit *unit)
{
    const auto dir = unit->path();
    auto mf = parseToml(dir / "manifest.toml");
    if (!mf)
        return std::unexpected(mf.error());
    auto kind = readUnitKind(*mf, dir);
    if (!kind)
        return std::unexpected(kind.error());
    if (*kind != unit->objectKind())
        return std::unexpected(std::format("'{}' does not contain an EDL {}.", dir.string(), unit->objectKindString()));

    return mf;
}

/**
 * Values of a manifest that only a unit itself can set.
 */
struct EDLUnitProtectedValues {
    std::string generatorId;
    std::string collectionMoniker;
};

/**
 * Read the properties all units have in common from a manifest, and the attributes of the unit.
 */
static std::expected<EDLUnitProtectedValues, std::string> readUnitCommon(EDLUnit *unit, const toml::table &mf)
{
    const auto dir = unit->path();

    if (const auto node = mf.get("time_created")) {
        const auto tdt = node->as_date_time();
        if (tdt == nullptr)
            return std::unexpected(std::format("Unit '{}' has an invalid creation time.", dir.string()));
        const auto dt = edl::fromToml(tdt->get());
        if (!dt.has_value())
            return std::unexpected(std::format("Unit '{}' has a creation time we can not convert.", dir.string()));
        unit->setTimeCreated(*dt);
    }

    // The collection is the only unit that has no parent, it defines the ID all of its children
    // must have, if they have one at all. A collection without an ID is no valid collection.
    const auto cidStr = readTomlString(mf, "collection_id", dir);
    if (!cidStr)
        return std::unexpected(cidStr.error());
    if (cidStr->empty()) {
        if (unit->parent() == nullptr)
            return std::unexpected(std::format("Collection '{}' has no collection ID.", dir.string()));
    } else {
        const auto cid = Uuid::fromHex(*cidStr);
        if (!cid.has_value())
            return std::unexpected(std::format("Unit '{}' has an invalid collection ID: {}", dir.string(), *cidStr));
        // an all-zero ID means "no ID" everywhere else
        if (cid->isEmpty())
            return std::unexpected(std::format("Unit '{}' has an empty collection ID.", dir.string()));
        if (unit->parent() == nullptr)
            unit->setCollectionId(*cid);
        else if (*cid != unit->collectionId())
            return std::unexpected(
                std::format(
                    "Unit '{}' belongs to a different collection ({}) than its parent ({}).",
                    dir.string(),
                    *cidStr,
                    unit->collectionId().toHex()));
    }

    if (const auto node = mf.get("authors")) {
        const auto authors = node->as_array();
        if (authors == nullptr)
            return std::unexpected(std::format("Authors of unit '{}' are not a list.", dir.string()));
        for (const auto &authorNode : *authors) {
            const auto tab = authorNode.as_table();
            if (tab == nullptr)
                return std::unexpected(std::format("Unit '{}' has an invalid author entry.", dir.string()));
            EDLAuthor author;
            for (const auto &[key, value] : *tab) {
                const auto strValue = value.as_string();
                if (strValue == nullptr)
                    return std::unexpected(
                        std::format("Author value '{}' of unit '{}' is not a string.", key.str(), dir.string()));
                if (key == "name")
                    author.name = strValue->get();
                else if (key == "email")
                    author.email = strValue->get();
                else
                    author.values[std::string(key.str())] = strValue->get();
            }
            unit->addAuthor(author);
        }
    }

    const auto stateStr = readTomlString(mf, "state", dir);
    if (!stateStr)
        return std::unexpected(stateStr.error());
    const auto state = edlUnitStateFromString(*stateStr);
    if (!state.has_value())
        return std::unexpected(std::format("Unit '{}' has unknown state '{}'.", dir.string(), *stateStr));
    unit->setState(*state);

    EDLUnitProtectedValues pvalues;
    if (auto v = readTomlString(mf, "generator", dir); v)
        pvalues.generatorId = std::move(*v);
    else
        return std::unexpected(v.error());
    if (auto v = readTomlString(mf, "collection_moniker", dir); v)
        pvalues.collectionMoniker = std::move(*v);
    else
        return std::unexpected(v.error());

    // attributes are optional
    const auto attrFname = dir / "attributes.toml";
    const auto attrFileType = metadataFileTypeOf(attrFname);
    if (!attrFileType)
        return std::unexpected(attrFileType.error());
    if (*attrFileType != fs::file_type::not_found) {
        if (*attrFileType != fs::file_type::regular)
            return std::unexpected(std::format("'{}' is not a regular file.", attrFname.string()));
        auto attrs = parseToml(attrFname);
        if (!attrs)
            return std::unexpected(attrs.error());
        unit->setAttributes(edl::fromTomlTable(*attrs));
    }

    return pvalues;
}

/**
 * A data section of a manifest: Either a list of files, or the pattern to find them with.
 */
struct EDLDataSection {
    EDLDataFile dataFile;
    std::string scanPattern;
};

static std::expected<EDLDataSection, std::string> readDataSection(const toml::node &node, const fs::path &dir)
{
    const auto tab = node.as_table();
    if (tab == nullptr)
        return std::unexpected(std::format("Dataset '{}' has an invalid data section.", dir.string()));

    EDLDataSection section;
    for (const auto &[key, target] : std::initializer_list<std::pair<std::string_view, std::string *>>{
             {"file_type",    &section.dataFile.fileType },
             {"media_type",   &section.dataFile.mediaType},
             {"class",        &section.dataFile.className},
             {"summary",      &section.dataFile.summary  },
             {"scan_pattern", &section.scanPattern       }
    }) {
        auto value = readTomlString(*tab, key, dir);
        if (!value)
            return std::unexpected(value.error());
        *target = std::move(*value);
    }

    if (const auto partsNode = tab->get("parts")) {
        const auto parts = partsNode->as_array();
        if (parts == nullptr)
            return std::unexpected(std::format("Data parts of dataset '{}' are not a list.", dir.string()));
        for (const auto &partNode : *parts) {
            const auto partTab = partNode.as_table();
            if (partTab == nullptr)
                return std::unexpected(std::format("Dataset '{}' has an invalid data part entry.", dir.string()));
            const auto fname = readTomlString(*partTab, "fname", dir);
            if (!fname)
                return std::unexpected(fname.error());

            // a part without an index is the only part of its data file
            int index = -1;
            if (const auto indexNode = partTab->get("index")) {
                const auto indexValue = indexNode->as_integer();
                if (indexValue == nullptr || indexValue->get() < -1 || !std::in_range<int>(indexValue->get()))
                    return std::unexpected(
                        std::format("Data part '{}' of dataset '{}' has an invalid index.", *fname, dir.string()));
                index = static_cast<int>(indexValue->get());
            }

            EDLDataPart rawPart;
            rawPart.filename = *fname;
            rawPart.index = index;
            auto part = checkedDataPart(rawPart);
            if (!part)
                return std::unexpected(std::format("Invalid data part in '{}': {}", dir.string(), part.error()));
            section.dataFile.parts.push_back(*part);
        }
    }

    // a file found by scanning can't be described any further, as we don't know what it is yet
    if (!section.scanPattern.empty()
        && (tab->contains("parts") || !section.dataFile.fileType.empty() || !section.dataFile.mediaType.empty()
            || !section.dataFile.className.empty()))
        return std::unexpected(
            std::format("Dataset '{}' has a data section with a scan pattern and other data details.", dir.string()));

    // The parts of a file with more than one part must all have a different index.
    // Parts may be listed in any order in the manifest, but are used in the order of their index.
    auto &parts = section.dataFile.parts;
    if (parts.size() > 1) {
        std::ranges::stable_sort(parts, {}, &EDLDataPart::index);
        if (parts.front().index < 0)
            return std::unexpected(std::format("Data part of dataset '{}' has no index.", dir.string()));
        const auto dup = std::ranges::adjacent_find(parts, {}, &EDLDataPart::index);
        if (dup != parts.end())
            return std::unexpected(
                std::format("Index {} is used by more than one data part of dataset '{}'.", dup->index, dir.string()));
    }

    return section;
}

std::expected<void, std::string> EDLDataset::loadFromDisk()
{
    auto mf = readUnitManifest(this);
    if (!mf)
        return std::unexpected(mf.error());
    const auto pvalues = readUnitCommon(this, *mf);
    if (!pvalues)
        return std::unexpected(pvalues.error());
    setGeneratorId(pvalues->generatorId);
    setCollectionMoniker(pvalues->collectionMoniker);
    setLoadedFromDisk();

    const auto dir = path();
    if (const auto dataNode = mf->get("data")) {
        auto section = readDataSection(*dataNode, dir);
        if (!section)
            return std::unexpected(section.error());
        if (section->scanPattern.empty()) {
            if (auto r = setDataFile(section->dataFile); !r)
                return r;
        } else {
            setDataScanPattern(section->scanPattern, section->dataFile.summary);
        }
    }

    // auxiliary data is an array of tables, but used to be a single table in older files
    if (const auto auxNode = mf->get("data_aux")) {
        std::vector<const toml::node *> auxSectionNodes;
        if (const auto auxArr = auxNode->as_array()) {
            for (const auto &node : *auxArr)
                auxSectionNodes.push_back(&node);
        } else {
            auxSectionNodes.push_back(auxNode);
        }

        std::vector<EDLDataFile> auxFiles;
        for (const auto node : auxSectionNodes) {
            auto section = readDataSection(*node, dir);
            if (!section)
                return std::unexpected(section.error());
            if (section->scanPattern.empty())
                auxFiles.push_back(std::move(section->dataFile));
            else
                addAuxDataScanPattern(section->scanPattern, section->dataFile.summary);
        }
        if (auto r = setAuxDataFiles(auxFiles); !r)
            return r;
    }

    // scan patterns only help to write metadata while data is being recorded, and must
    // be resolved into actual files once the recording is complete
    if (state() != EDLUnitState::RECORDING && (!dataScanPattern().first.empty() || !auxDataScanPatterns().empty()))
        return std::unexpected(
            std::format("Dataset '{}' has a scan pattern, but is not being recorded anymore.", dir.string()));

    return {};
}

std::expected<void, std::string> EDLGroup::loadFromDisk()
{
    auto mf = readUnitManifest(this);
    if (!mf)
        return std::unexpected(mf.error());
    const auto pvalues = readUnitCommon(this, *mf);
    if (!pvalues)
        return std::unexpected(pvalues.error());
    setGeneratorId(pvalues->generatorId);
    setCollectionMoniker(pvalues->collectionMoniker);
    setLoadedFromDisk();

    const auto dir = path();
    std::vector<fs::path> subdirs;
    std::error_code ec;
    for (auto it = fs::directory_iterator(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const auto &entryPath = it->path();

        // only directories with a manifest are EDL units, anything else is no part of the tree
        const auto entryType = fileTypeOf(entryPath, false);
        if (!entryType)
            return std::unexpected(entryType.error());
        const bool isLink = *entryType == fs::file_type::symlink;
        const auto targetType = isLink ? fileTypeOf(entryPath) : entryType;
        if (!targetType)
            return std::unexpected(
                std::format(
                    "'{}' is a symbolic link that can not be resolved: {}",
                    entryPath.string(),
                    targetType.error()));
        if (*targetType != fs::file_type::directory)
            continue;

        const auto manifestType = metadataFileTypeOf(entryPath / "manifest.toml");
        if (!manifestType)
            return std::unexpected(manifestType.error());
        if (*manifestType != fs::file_type::regular)
            continue;

        // a link to a unit could make it appear in more than one place, or even inside of itself
        if (isLink)
            return std::unexpected(
                std::format(
                    "'{}' is a symbolic link to an EDL unit, which is not allowed in an EDL tree.",
                    entryPath.string()));
        subdirs.push_back(entryPath);
    }
    if (ec)
        return std::unexpected(std::format("Unable to read directory '{}': {}", dir.string(), ec.message()));
    std::ranges::sort(subdirs);

    for (const auto &subdir : subdirs) {
        // we need to know what a unit is before we can create it
        auto childMf = parseToml(subdir / "manifest.toml");
        if (!childMf)
            return std::unexpected(childMf.error());
        auto kind = readUnitKind(*childMf, subdir);
        if (!kind)
            return std::unexpected(kind.error());

        std::shared_ptr<EDLUnit> child;
        if (*kind == EDLUnitKind::GROUP)
            child = std::make_shared<EDLGroup>();
        else if (*kind == EDLUnitKind::DATASET)
            child = std::make_shared<EDLDataset>();
        else
            return std::unexpected(
                std::format("'{}' is an EDL collection, which can not be part of another unit.", subdir.string()));

        // name the unit exactly like its directory, and give it the path & collection ID of its parent
        child->setPath(subdir);
        addChild(child);
        if (auto r = child->loadFromDisk(); !r)
            return r;
    }

    return {};
}

std::expected<std::shared_ptr<EDLCollection>, std::string> EDLCollection::load(const fs::path &path)
{
    if (path.empty())
        return std::unexpected("No path to load an EDL collection from was given.");

    // The unit name is the last path component, so the path must be absolute and must not end
    // with a separator. We keep symbolic links in the path, as it is what the user chose, unless
    // a ".." follows one: that leads somewhere else than just removing the previous component.
    std::error_code ec;
    auto dir = fs::absolute(path, ec);
    if (!ec) {
        if (std::ranges::contains(dir, fs::path("..")))
            dir = fs::weakly_canonical(dir, ec);
        else
            dir = dir.lexically_normal();
    }
    if (ec)
        return std::unexpected(std::format("Unable to resolve path '{}': {}", path.string(), ec.message()));
    if (!dir.has_filename())
        dir = dir.parent_path();

    const auto dirType = fileTypeOf(dir);
    if (!dirType)
        return std::unexpected(dirType.error());
    if (*dirType == fs::file_type::not_found)
        return std::unexpected(std::format("'{}' does not exist.", path.string()));
    if (*dirType != fs::file_type::directory)
        return std::unexpected(std::format("'{}' is not a directory.", path.string()));
    const auto manifestType = metadataFileTypeOf(dir / "manifest.toml");
    if (!manifestType)
        return std::unexpected(manifestType.error());
    if (*manifestType != fs::file_type::regular)
        return std::unexpected(std::format("'{}' contains no EDL collection.", path.string()));

    auto collection = std::make_shared<EDLCollection>();
    collection->setPath(dir);
    if (auto r = collection->loadFromDisk(); !r)
        return std::unexpected(r.error());

    return collection;
}
