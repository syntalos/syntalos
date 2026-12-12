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

#include <chrono>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <datactl/uuid.h>
#include <datactl/streammeta.h>

namespace Syntalos
{

namespace fs = std::filesystem;

using EdlDateTime = std::chrono::zoned_time<std::chrono::system_clock::duration>;

EdlDateTime edlCurrentDateTime();

/**
 * Type of an EDL unit.
 */
enum class EDLUnitKind {
    UNKNOWN,
    COLLECTION,
    GROUP,
    DATASET
};

/**
 * State of the data an EDL unit describes.
 */
enum class EDLUnitState {
    COMPLETE,  ///< all data was recorded, the metadata is final
    RECORDING, ///< data was still being recorded when the metadata was written
    RECOVERED  ///< the recording was interrupted, and its metadata was fixed up afterwards
};

/**
 * Author information for an EDL collection.
 */
class EDLAuthor
{
public:
    explicit EDLAuthor(const std::string &aName, const std::string &aEmail)
        : name(aName),
          email(aEmail)
    {
    }
    explicit EDLAuthor()
        : name({}),
          email({})
    {
    }

    bool isValid() const
    {
        return !name.empty();
    }

    std::string name;
    std::string email;
    std::map<std::string, std::string> values;
};

class EDLDataPart
{
public:
    explicit EDLDataPart()
        : index(-1),
          filename({})
    {
    }
    explicit EDLDataPart(const std::string &fname)
        : index(-1)
    {
        const auto path = fs::path(fname);
        filename = path.has_filename() ? path.filename().string() : fname;
    }
    explicit EDLDataPart(const fs::path &path)
        : index(-1)
    {
        filename = path.has_filename() ? path.filename().string() : path.string();
    }

    int index;
    std::string filename;
};

class EDLDataFile
{
public:
    explicit EDLDataFile() {}

    std::string className;
    std::string fileType;
    std::string mediaType;
    std::string summary;
    std::vector<EDLDataPart> parts;
};

class EDLGroup;
class EDLDataset;

/**
 * @brief Base class for all EDL entities
 */
class EDLUnit
{
    friend class EDLGroup;

public:
    explicit EDLUnit(EDLUnitKind kind, EDLUnit *parent = nullptr);
    virtual ~EDLUnit();

    EDLUnit(const EDLUnit &) = delete;
    EDLUnit &operator=(const EDLUnit &) = delete;

    EDLUnitKind objectKind() const;
    std::string objectKindString() const;
    EDLUnit *parent() const;

    std::string name() const;
    virtual std::expected<void, std::string> setName(const std::string &name);

    /**
     * @brief Time this unit was created.
     *
     * Empty if no time was set yet. A new unit that has no creation time when it is saved
     * gets the current time. A unit loaded from disk without a creation time can not be saved
     * until a time is set, so we never make one up for existing data.
     */
    std::optional<EdlDateTime> timeCreated() const;
    void setTimeCreated(const EdlDateTime &time);

    Uuid collectionId() const;
    virtual void setCollectionId(const Uuid &uuid);

    /**
     * @brief State of the data described by this unit.
     *
     * Saved as the `state` entry of the manifest, which is omitted for complete units.
     * An explicit `state = 'complete'` entry is read as a complete unit as well.
     */
    EDLUnitState state() const;
    void setState(EDLUnitState state);

    /**
     * @brief Get part of the long collection-id as a short tag in e.g. filenames
     * @return Collection ID fragment string for use as short tag
     */
    std::string collectionShortTag() const;

    void addAuthor(const EDLAuthor &author);
    std::vector<EDLAuthor> authors() const;

    fs::path path() const;
    void setPath(const fs::path &path);

    fs::path rootPath() const;

    std::map<std::string, MetaValue> attributes() const;
    void setAttributes(const std::map<std::string, MetaValue> &attributes);
    void insertAttribute(const std::string &key, const MetaValue &value);

    /**
     * True if the unit is externally managed and not controlled by
     * its current parent group. This allows it to be saved by a different
     * owning process or thread.
     *
     * Only the unit's own metadata is saved elsewhere then: units inside a detached group
     * that are not detached themselves are still saved together with the rest of the tree.
     * The attributes of a detached unit are never saved by us.
     */
    bool isDetached() const;
    void setDetached(bool detached);

    virtual std::expected<void, std::string> validate(bool recursive = true);

    /**
     * @brief Save this unit, and everything below it.
     *
     * Saving always writes as much metadata as it can: a unit that can't be saved never keeps
     * anything else from being saved. All problems are reported together.
     * A unit is only saved if all units above it are saved as well, see ensureSaved().
     */
    virtual std::expected<void, std::string> save();

    /**
     * @brief Save only this unit, but never any of the units below it.
     */
    virtual std::expected<void, std::string> saveSelf();

    /**
     * @brief Make sure this unit and all units above it have metadata on disk.
     *
     * Data can only be found if all units above it have metadata, so this is checked
     * before anything is saved. Units without metadata get provisional metadata.
     */
    std::expected<void, std::string> ensureParentSaved();

    /**
     * @brief Save a provisional snapshot of the metadata, while data is still being recorded.
     *
     * The manifest written by this function carries a `state = 'recording'` entry, which marks
     * the unit as incomplete. A later save() replaces the snapshot with the final metadata.
     * If that never happens (because the process writing the data died), the snapshot is what
     * allows the recording to be completed afterwards.
     *
     * Data that is registered via a scan pattern can not be listed as long as it is
     * being written, so the pattern itself is stored in the manifest instead.
     */
    virtual std::expected<void, std::string> saveProvisional();

    std::string serializeManifest();
    std::string serializeAttributes();

protected:
    /**
     * A pattern to find data files by, with the summary text for the found data.
     */
    using ScanPattern = std::pair<std::string, std::string>;

    void setObjectKind(const EDLUnitKind &kind);
    void setParent(EDLUnit *parent);

    virtual void setRootPath(const fs::path &root);

    void setDataObjects(std::optional<EDLDataFile> dataFile, const std::vector<EDLDataFile> &auxDataFiles = {});
    void setPendingScanPatterns(const ScanPattern &dataPattern, const std::vector<ScanPattern> &auxDataPatterns = {});

    /**
     * Write the manifest and attributes of this unit, and make them permanent on disk.
     */
    std::expected<void, std::string> saveMetadataFiles();

    virtual std::string generatorId() const;
    virtual void setGeneratorId(const std::string &idString);

    void setCollectionMoniker(const std::string &moniker);
    std::string collectionMoniker() const;

    /**
     * @brief Load the metadata of this unit from the directory set with setPath().
     *
     * Groups load all of their children as well.
     */
    virtual std::expected<void, std::string> loadFromDisk() = 0;

    /**
     * @brief Mark this unit as read from disk by loadFromDisk().
     */
    void setLoadedFromDisk();

private:
    class Private;
    std::unique_ptr<Private> d;

    std::expected<void, std::string> saveManifest();
    std::expected<void, std::string> saveAttributes();
};

/**
 * @brief An EDL dataset
 *
 * A set of data files which belongs together
 * (usually data of the same modality from the same source)
 */
class EDLDataset final : public EDLUnit
{
public:
    explicit EDLDataset(EDLGroup *parent = nullptr);
    EDLDataset(const std::string &name, EDLGroup *parent = nullptr);
    ~EDLDataset();

    EDLDataset(const EDLDataset &) = delete;
    EDLDataset &operator=(const EDLDataset &) = delete;

    std::expected<void, std::string> saveSelf() override;
    std::expected<void, std::string> saveProvisional() override;

    bool isEmpty() const;

    /**
     * @brief Register the primary data file of this dataset.
     *
     * Only the last component of the given name is used, and it is made safe to use
     * as file name. If no usable name is left, e.g. for ".." or the name of a metadata file
     * like "manifest.toml", a generic name is used instead.
     *
     * @return Absolute path to write the data to.
     */
    fs::path setDataFile(const std::string &fname, const std::string &summary = {});

    /**
     * @brief Add a part to the primary data file of this dataset.
     *
     * The name is handled like the one given to setDataFile().
     *
     * @return Absolute path to write the part to.
     */
    fs::path addDataFilePart(const std::string &fname, int index = -1);
    EDLDataFile dataFile() const;

    /**
     * @brief Register an auxiliary data file, which accompanies the primary data.
     *
     * The key groups the parts of an auxiliary data file while they are added
     * with addAuxDataFilePart(). It only exists in memory and is never saved,
     * and it is the name the file is stored as if none is given. Registering a file with the same key
     * again replaces its previous entry.
     * The file name is handled like the one given to setDataFile(), but a name that can't
     * be used is an error.
     *
     * @return Absolute path to write the file to.
     */
    std::expected<fs::path, std::string> addAuxDataFile(
        const std::string &fname,
        const std::string &summary = {},
        const std::string &key = {});

    /**
     * @brief Add a part to the auxiliary data file with the given key.
     *
     * A new auxiliary data file is registered if no file has this key yet.
     * Auxiliary data files that were loaded or set with setAuxDataFiles() have the filename
     * of their first part as key.
     *
     * @return Absolute path to write the part to.
     */
    std::expected<fs::path, std::string> addAuxDataFilePart(
        const std::string &fname,
        const std::string &key = {},
        int index = -1);

    /**
     * @brief Set a pattern to find data files
     * @param wildcard Wildcard to find generated data
     *
     * Set a pattern to find generated data when the dataset object
     * is saved, if the data was generated externally and could not
     * be registered properly with addDataPartFilename().
     */
    void setDataScanPattern(const std::string &wildcard, const std::string &summary = {});
    void addAuxDataScanPattern(const std::string &wildcard, const std::string &summary = {});

    /**
     * @brief Get absolute path for data with a given basename
     * Retrieve an absolute path for the given basename in this dataset.
     * The data is *not* registered with the dataset, to add it properly,
     * you need to register a scan pattern.
     * The use of this pattern is discouraged, try to add new data explicitly
     * rather then implicitly.
     *
     * This function ensures the path to the selected data exists, but the data
     * file itself may not be present on disk.
     * An empty path may be returned in case no path could be created.
     */
    fs::path pathForDataBasename(const std::string &baseName);

    /**
     * @brief Return absolute path to data file on disk.
     * This function will just return the absolute path of the given data part
     * on disk. If the data part passed as parameter does not belong to this
     * dataset, an invalid part will be returned.
     * The function will not check for existence of the file!
     *
     * @param dpart The data part to resolve
     * @return Absolute filepath
     */
    fs::path pathForDataPart(const EDLDataPart &dpart);

    /**
     * @brief Replace the primary data file of this dataset.
     *
     * Unlike setDataFile() with a filename, this keeps all properties of the given data file,
     * like explicitly set file and media types, and parts in subdirectories.
     * All parts must be relative paths within the dataset directory, otherwise
     * an error is returned and nothing is changed.
     */
    std::expected<void, std::string> setDataFile(const EDLDataFile &dataFile);

    /**
     * @brief Auxiliary data files of this dataset, in the order they are listed in the manifest.
     *
     * Files that will be found by a scan pattern are not part of this list
     * until the patterns are resolved.
     */
    std::vector<EDLDataFile> auxDataFiles() const;

    /**
     * @brief Replace all auxiliary data files of this dataset.
     *
     * All parts must be relative paths within the dataset directory, otherwise
     * an error is returned and nothing is changed.
     */
    std::expected<void, std::string> setAuxDataFiles(const std::vector<EDLDataFile> &auxFiles);

    /**
     * @brief The pattern to find primary data files with, and its summary.
     */
    std::pair<std::string, std::string> dataScanPattern() const;

    /**
     * @brief The patterns to find auxiliary data files with, mapped to their summaries.
     */
    std::map<std::string, std::string> auxDataScanPatterns() const;

    /**
     * @brief Replace all scan patterns with the files they currently match.
     *
     * Saving a dataset lists the files its scan patterns currently match in the manifest
     * as well, but keeps the patterns. The primary data file is updated with what was found,
     * but auxiliary files found by scanning are not added to auxDataFiles().
     * Resolving the patterns beforehand allows to look at or modify the resulting file lists first.
     * If not all files could be looked for, the patterns are kept and an error is returned.
     */
    std::expected<void, std::string> resolveScanPatterns();

private:
    class Private;
    std::unique_ptr<Private> d;

    std::expected<void, std::string> loadFromDisk() override;
    std::vector<EDLDataFile> _locked_resolveScanPatterns(std::vector<std::string> &errors);
    std::expected<std::vector<std::string>, std::string> findFilesByPattern(const std::string &wildcard) const;
};

/**
 * Flag to influence how EDL units are loaded.
 */
enum class EDLCreateFlag {
    OPEN_ONLY,      /// Unit will only be opened, never created
    CREATE_OR_OPEN, /// Unit will be opened if it exists, and created otherwise
    MUST_CREATE     /// Unit *must* be created, it is an error if it already exists
};

/**
 * @brief A grouping of groups or datasets
 */
class EDLGroup : public EDLUnit
{
public:
    explicit EDLGroup(EDLGroup *parent = nullptr);
    EDLGroup(const std::string &name, EDLGroup *parent = nullptr);
    ~EDLGroup();

    EDLGroup(const EDLGroup &) = delete;
    EDLGroup &operator=(const EDLGroup &) = delete;

    std::expected<void, std::string> setName(const std::string &name) override;
    void setRootPath(const fs::path &root) override;
    void setCollectionId(const Uuid &uuid) override;

    std::vector<std::shared_ptr<EDLUnit>> children() const;
    void addChild(const std::shared_ptr<EDLUnit> &edlObj);

    std::expected<std::shared_ptr<EDLGroup>, std::string> groupByName(
        const std::string &name,
        EDLCreateFlag flag = EDLCreateFlag::OPEN_ONLY);
    std::expected<std::shared_ptr<EDLDataset>, std::string> datasetByName(
        const std::string &name,
        EDLCreateFlag flag = EDLCreateFlag::OPEN_ONLY);

    std::expected<void, std::string> save() override;
    std::expected<void, std::string> saveProvisional() override;
    std::expected<void, std::string> validate(bool recursive = true) override;

protected:
    std::expected<void, std::string> loadFromDisk() override;

private:
    class Private;
    std::unique_ptr<Private> d;

    void _locked_addChild(const std::shared_ptr<EDLUnit> &edlObj);
    std::vector<std::string> saveChildren(bool provisional);
};

/**
 * @brief A collection of groups and datasets
 */
class EDLCollection final : public EDLGroup
{
public:
    explicit EDLCollection(const std::string &name = {}, const Uuid &uuid = {});
    ~EDLCollection() override;

    EDLCollection(const EDLCollection &) = delete;
    EDLCollection &operator=(const EDLCollection &) = delete;

    std::string generatorId() const override;
    void setGeneratorId(const std::string &idString) override;

    std::string collectionMoniker() const;
    void setCollectionHasMoniker(bool useMoniker);

    /**
     * @brief Load an EDL collection from disk.
     *
     * Subdirectories without a manifest are not part of the EDL tree, and are skipped.
     * Loading fails if any unit can not be read completely, if a unit belongs to a different
     * collection, or if a unit is a symbolic link.
     * Loading changes nothing on disk.
     *
     * @param path Directory of the collection.
     */
    static std::expected<std::shared_ptr<EDLCollection>, std::string> load(const fs::path &path);

private:
    class Private;
    std::unique_ptr<Private> d;
};

} // namespace Syntalos
