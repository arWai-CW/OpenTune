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
    juce::File start;
    if (saving)
        start = currentFile_ != juce::File{} ? currentFile_
            : juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("OpenTune.otedits");
    else
    {
        start = openDirectoryFor(*controller);
        if (!start.isDirectory() && start.createDirectory().failed())
            start = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory);
    }
    chooser_ = std::make_unique<juce::FileChooser>(
        saving ? (saveAs ? LOC(kSaveProjectAs) : LOC(kSaveProject)) : LOC(kOpenProjectDialog),
                                                   start, "*.otedits", true, false, &parent_);
    const auto flags = saving ? juce::FileBrowserComponent::saveMode
                              : juce::FileBrowserComponent::openMode;
    chooser_->launchAsync(flags | juce::FileBrowserComponent::canSelectFiles,
        [this, controller, saving](const juce::FileChooser& chooser) {
            const auto file = chooser.getResult();
            const auto finished = std::move(chooser_);
            if (file == juce::File{} || controller_() != controller)
                return;
            if (saving)
            {
                const auto destination = file.hasFileExtension("otedits") ? file : file.withFileExtension("otedits");
                if (destination.existsAsFile())
                {
                    ConfirmDialogContent::launch(new ConfirmDialogContent(
                        LOC(kOverwriteExistingProject),
                        LOC(kOverwriteExistingProjectMessage) + "\n\n" + destination.getFullPathName(),
                        { {LOC(kCancel), nullptr, true},
                          {LOC_RAW("Overwrite"), [this, controller, destination, lifetime = std::weak_ptr<int>(lifetime_)] {
                               if (!lifetime.expired() && controller_() == controller)
                                   save(*controller, destination, true);
                           }} }), &parent_);
                }
                else
                    save(*controller, destination, false);
            }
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

void ProjectFileEditor::save(OpenTuneDocumentController& controller, const juce::File& file, bool replace)
{
    if (!exportEdits(controller, file, replace))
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
