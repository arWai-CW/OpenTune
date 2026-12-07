#pragma once

#include "VocalCleanup.h"
#include "../Content/ContentKey.h"
#include "../Utils/UndoManager.h"
#include <functional>

namespace OpenTune::VocalCleanup {

class EditAction final : public UndoAction {
public:
    using Apply = std::function<void(ContentKey, Regions)>;

    EditAction(Apply apply, ContentKey key, Regions before, Regions after)
        : apply_(std::move(apply)), key_(key), before_(std::move(before)), after_(std::move(after)) {}

    void undo() override { apply_(key_, before_); }
    void redo() override { apply_(key_, after_); }
    juce::String getDescription() const override { return "Vocal cleanup"; }
    bool dependsOnContent(ContentKey key) const noexcept override { return key_ == key; }

private:
    Apply apply_;
    ContentKey key_;
    Regions before_, after_;
};

} // namespace OpenTune::VocalCleanup
