#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

namespace OpenTune {

class MenuBarComponent;
class OpenTuneDocumentController;

namespace ProjectBackup {

class ProjectFileEditor
{
public:
    using Controller = std::function<OpenTuneDocumentController*()>;
    ProjectFileEditor(juce::Component& parent, MenuBarComponent& menu, Controller controller)
        : parent_(parent), menu_(menu), controller_(std::move(controller)) {}

    bool choose(bool save, bool saveAs = false);
    bool open(const juce::File&);
    void clearRecent();

private:
    void save(OpenTuneDocumentController&, const juce::File&, bool replace);
    void remember(const juce::File&);

    juce::Component& parent_;
    MenuBarComponent& menu_;
    Controller controller_;
    juce::File currentFile_;
    std::vector<juce::File> recent_;
    std::unique_ptr<juce::FileChooser> chooser_;
    std::shared_ptr<int> lifetime_{std::make_shared<int>(0)};
};

} // namespace ProjectBackup
} // namespace OpenTune
