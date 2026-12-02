#include "AraEditBackup.h"
#include "../ARA/OpenTuneDocumentController.h"
#include "../Utils/AppLogger.h"
#include "../Utils/AtomicFileCommit.h"

#include <juce_cryptography/juce_cryptography.h>
#include <algorithm>
#include <type_traits>
#include <unordered_set>

namespace OpenTune {

struct ProjectBackupAccess
{
    static juce::File projectFile(OpenTuneDocumentController& controller)
    {
        return controller.backupProject_.file();
    }

    static juce::String documentName(OpenTuneDocumentController& controller)
    {
        if (const auto* document = controller.getDocument())
            return juce::String::fromUTF8(document->getName());
        return {};
    }

    static juce::String documentSuffix(OpenTuneDocumentController& controller, const juce::String& name)
    {
        juce::StringArray sourceIds;
        if (const auto* document = controller.getDocument())
            for (const auto* source : document->getAudioSources())
                sourceIds.add(juce::String(source->getPersistentID()));
        sourceIds.sort(false);
        juce::MemoryOutputStream identity;
        identity.writeString(name);
        for (const auto& id : sourceIds)
            identity.writeString(id);
        return juce::SHA256(identity.getData(), identity.getDataSize()).toHexString().substring(0, 16);
    }

    static bool write(OpenTuneDocumentController& controller, juce::OutputStream& stream)
    {
        const auto* document = controller.getDocument();
        if (document == nullptr)
            return false;
        const juce::ARAStoreObjectsFilter filter(document);
        std::vector<const AudioModification*> bindings;
        bindings.reserve(filter.getAudioModificationsToStore().size());
        for (const auto* araModification : filter.getAudioModificationsToStore())
            if (const auto* modification = controller.findAudioModification(araModification->getPersistentID());
                modification != nullptr && modification->hasContentState())
                bindings.push_back(modification);
        return controller.writeArchive(stream, bindings, "ARA-BACKUP: export");
    }

    static ProjectBackup::ImportResult read(OpenTuneDocumentController& controller, juce::InputStream& stream)
    {
        ProjectBackup::ImportResult result;
        if (controller.getDocument() != nullptr && !controller.getDocumentController()->isHostEditingDocument())
            result.ok = controller.restoreArchive(stream, nullptr, nullptr, "ARA-BACKUP: import",
                                                   result.total, result.restored);
        return result;
    }

    static bool coversDocument(OpenTuneDocumentController& controller, const juce::ARAStoreObjectsFilter& filter)
    {
        const auto* document = controller.getDocument();
        if (document == nullptr || !filter.shouldStoreDocumentData())
            return false;

        const juce::ARAStoreObjectsFilter wholeDocument(document);
        const auto covers = [](const auto& actual, const auto& expected) {
            if (actual.size() != expected.size())
                return false;
            if (actual == expected)
                return true;
            using Object = typename std::decay_t<decltype(actual)>::value_type;
            const std::unordered_set<Object> members(actual.begin(), actual.end());
            return std::all_of(expected.begin(), expected.end(),
                               [&](const auto* object) { return members.count(object) != 0; });
        };
        return covers(filter.getAudioSourcesToStore(), wholeDocument.getAudioSourcesToStore())
            && covers(filter.getAudioModificationsToStore(), wholeDocument.getAudioModificationsToStore());
    }
};

namespace ProjectBackup {
namespace {

template<typename Write>
bool writeFile(const juce::File& file, Write write, bool replace = true)
{
    const juce::TemporaryFile temporary(file);
    {
        juce::FileOutputStream output(temporary.getFile());
        if (!output.openedOk() || !write(output))
            return false;
        output.flush();
        if (output.getStatus().failed())
            return false;
    }
    return commitFileAtomically(temporary.getFile(), file, replace) == FileCommitResult::Done;
}

void logBackupFailure() noexcept
{
    try { AppLogger::logNoThrow("ARA-BACKUP: could not write automatic edit backup"); }
    catch (...) {}
}

auto backupsIn(const juce::File& directory)
{
    auto files = directory.findChildFiles(juce::File::findFiles, false, "*.otedits");
    for (int i = files.size(); --i >= 0;)
    {
        const auto name = files.getReference(i).getFileNameWithoutExtension();
        if (name.length() != 15 || name[8] != '-'
            || !(name.substring(0, 8) + name.substring(9)).containsOnly("0123456789"))
            files.remove(i);
    }
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
        return a.getFileName() > b.getFileName();
    });
    return files;
}

juce::String backupName(juce::Time time)
{
    return time.formatted("%Y%m%d-%H%M%S") + ".otedits";
}

juce::File reaperBackupDirectory(OpenTuneDocumentController& controller)
{
    if (const auto project = ProjectBackupAccess::projectFile(controller); project != juce::File{})
        return project.getSiblingFile("OpenTune Backups").getChildFile(project.getFileNameWithoutExtension());
    return {};
}

juce::File fallbackBackupRoot()
{
    auto data = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("OpenTune");
#if defined(OPENTUNE_LIFECYCLE_TEST_DATA_DIR)
    const auto override = juce::SystemStats::getEnvironmentVariable("OPENTUNE_DATA_DIR", {});
    if (juce::File::isAbsolutePath(override))
        data = juce::File(override);
#endif
    return data.getChildFile("Backups");
}

} // namespace

juce::File openDirectoryFor(OpenTuneDocumentController& controller)
{
    const auto reaper = reaperBackupDirectory(controller);
    return reaper != juce::File{} ? reaper : fallbackBackupRoot();
}

juce::File directoryFor(OpenTuneDocumentController& controller)
{
    if (const auto reaper = reaperBackupDirectory(controller); reaper != juce::File{})
        return reaper;

    const auto documentName = ProjectBackupAccess::documentName(controller).trim();
    auto name = juce::File::createLegalFileName(documentName);
    if (name.isEmpty() || name == "." || name == "..")
        name = "Untitled";
    return fallbackBackupRoot().getChildFile(
        name + "-" + ProjectBackupAccess::documentSuffix(controller, documentName));
}

bool exportEdits(OpenTuneDocumentController& controller, const juce::File& file, bool replace)
{
    try {
        return writeFile(file, [&](auto& stream) { return ProjectBackupAccess::write(controller, stream); }, replace);
    } catch (...) {
        return false;
    }
}

ImportResult importEdits(OpenTuneDocumentController& controller, const juce::File& file)
{
    try {
        constexpr juce::int64 maxImportBytes = 256 * 1024 * 1024;
        juce::FileInputStream input(file);
        if (input.openedOk() && input.getTotalLength() <= maxImportBytes)
        {
            juce::BufferedInputStream buffered(input, 65536);
            return ProjectBackupAccess::read(controller, buffered);
        }
    } catch (...) {}
    return {};
}

bool writeBackup(const juce::File& directory, const juce::MemoryBlock& bytes, juce::Time now)
{
    if (directory.createDirectory().failed())
        return false;
    const auto previous = backupsIn(directory);
    auto destination = directory.getChildFile(backupName(now));
    if (!previous.isEmpty())
    {
        const auto& newest = previous.getReference(0);
        juce::MemoryBlock existing;
        if (newest.getSize() == static_cast<juce::int64>(bytes.getSize())
            && newest.loadFileAsData(existing) && existing == bytes)
            return true;
        const auto stamp = newest.getFileNameWithoutExtension();
        if (newest.getFileName() >= destination.getFileName())
        {
            const juce::Time newestTime(stamp.substring(0, 4).getIntValue(),
                stamp.substring(4, 6).getIntValue() - 1, stamp.substring(6, 8).getIntValue(),
                stamp.substring(9, 11).getIntValue(), stamp.substring(11, 13).getIntValue(),
                stamp.substring(13, 15).getIntValue());
            destination = directory.getChildFile(backupName(newestTime + juce::RelativeTime::seconds(1)));
            if (destination.getFileName() <= newest.getFileName())
                return false;
        }
    }
    if (!writeFile(destination, [&](auto& stream) { return stream.write(bytes.getData(), bytes.getSize()); }))
        return false;
    bool rotated = true;
    for (int i = 29; i < previous.size(); ++i)
        rotated = previous.getReference(i).deleteFile() && rotated;
    return rotated;
}

bool ArchiveCapture::coversDocument(OpenTuneDocumentController& controller,
                                   const juce::ARAStoreObjectsFilter& filter) noexcept
{
    try { return ProjectBackupAccess::coversDocument(controller, filter); }
    catch (...) { logBackupFailure(); }
    return false;
}

bool ArchiveCapture::write(const void* data, size_t size)
{
    if (!destination_.write(data, size))
        return false;
    if (complete_)
    {
        try { complete_ = copy_->write(data, size); }
        catch (...) { complete_ = false; }
    }
    return true;
}

bool ArchiveCapture::setPosition(juce::int64 position)
{
    if (position != destination_.getPosition())
        complete_ = false;
    return destination_.setPosition(position);
}

void ArchiveCapture::queueBackup(OpenTuneDocumentController& controller) noexcept
{
    try
    {
        if (!complete_)
        {
            logBackupFailure();
            return;
        }
        copy_.reset();
        static juce::ThreadPool worker(1);
        const auto directory = directoryFor(controller);
        const auto now = juce::Time::getCurrentTime();
        worker.addJob([directory, now, bytes = std::move(bytes_)] {
            try { if (writeBackup(directory, bytes, now)) return; }
            catch (...) {}
            logBackupFailure();
        });
    }
    catch (...) { logBackupFailure(); }
}

} // namespace ProjectBackup
} // namespace OpenTune
