#include "ProjectFileEditor.h"
#include "AraEditBackup.h"
#include "../Editor/ConfirmDialogContent.h"
#include "../Standalone/UI/MenuBarComponent.h"
#include "../Utils/LocalizationManager.h"

#include <algorithm>

namespace OpenTune::ProjectBackup {

bool ProjectFileEditor::choose(bool saving, bool saveAs)
{
    auto* controller = controller_();
    if (controller == nullptr)
        return false;
    if (chooser_ != nullptr)
        return true;
    auto start = directoryFor(*controller);
    if (!start.isDirectory() && start.createDirectory().failed())
        start = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory);
    if (saving)
        start = currentFile_ != juce::File{} ? currentFile_
            : juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("OpenTune.otedits");
    chooser_ = std::make_unique<juce::FileChooser>(
        saving ? (saveAs ? LOC(kSaveProjectAs) : LOC(kSaveProject)) : LOC(kOpenProjectDialog),
                                                   start, "*.otedits", true, false, &parent_);
    const auto flags = saving ? juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting
                              : juce::FileBrowserComponent::openMode;
    chooser_->launchAsync(flags | juce::FileBrowserComponent::canSelectFiles,
        [this, controller, saving](const juce::FileChooser& chooser) {
            const auto file = chooser.getResult();
            const auto finished = std::move(chooser_);
            if (file == juce::File{} || controller_() != controller)
                return;
            if (saving)
                save(*controller, file.hasFileExtension("otedits") ? file : file.withFileExtension("otedits"));
            else
                open(file);
        });
    return true;
}

bool ProjectFileEditor::open(const juce::File& file)
{
    auto* controller = controller_();
    if (controller == nullptr)
        return false;
    const auto result = importEdits(*controller, file);
    if (result.ok)
    {
        if (result.total == result.restored && result.restored != 0
            && file.getParentDirectory() != directoryFor(*controller))
            currentFile_ = file;
        remember(file);
    }
    ConfirmDialogContent::showMessage(&parent_, LOC(kOpenProjectDialog),
        result.ok ? Loc::format(LOC(kAraEditsRestored), juce::String(result.restored), juce::String(result.total))
                  : LOC(kAraEditsOpenFailed));
    return true;
}

void ProjectFileEditor::save(OpenTuneDocumentController& controller, const juce::File& file)
{
    if (!exportEdits(controller, file))
    {
        ConfirmDialogContent::showMessage(&parent_, LOC(kSaveProject), LOC(kAraEditsSaveFailed));
        return;
    }
    currentFile_ = file;
    remember(file);
}

void ProjectFileEditor::remember(const juce::File& file)
{
    recent_.erase(std::remove(recent_.begin(), recent_.end(), file), recent_.end());
    recent_.insert(recent_.begin(), file);
    if (recent_.size() > 10)
        recent_.pop_back();
    menu_.setRecentProjects(recent_);
}

void ProjectFileEditor::clearRecent()
{
    recent_.clear();
    menu_.setRecentProjects(recent_);
}

} // namespace OpenTune::ProjectBackup
