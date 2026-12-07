#pragma once

#include "VocalCleanup.h"
#include <juce_core/juce_core.h>

namespace OpenTune::VocalCleanup {

inline constexpr auto archiveTag = "VocalCleanup";

inline std::unique_ptr<juce::XmlElement> toXml(const Regions& regions)
{
    auto xml = std::make_unique<juce::XmlElement>(archiveTag);
    for (const auto& region : regions) {
        auto* child = xml->createNewChildElement("Region");
        child->setAttribute("begin", juce::String(region.begin, 16, true));
        child->setAttribute("end", juce::String(region.end, 16, true));
        child->setAttribute("kind", region.kind == Kind::Breath ? "breath" : "sibilant");
        child->setAttribute("gainDb", region.gainDb);
        if (region.fadeInOffset > 0.0)
            child->setAttribute("fadeInOffset", juce::String(region.fadeInOffset, 16, true));
        if (region.fadeOutOffset > 0.0)
            child->setAttribute("fadeOutOffset", juce::String(region.fadeOutOffset, 16, true));
    }
    return xml;
}

inline Regions fromXml(const juce::XmlElement* xml)
{
    Regions regions;
    if (xml != nullptr) {
        for (const auto* child : xml->getChildWithTagNameIterator("Region")) {
            const auto name = child->getStringAttribute("kind");
            if (name != "breath" && name != "sibilant")
                continue;
            const auto kind = name == "breath" ? Kind::Breath : Kind::Sibilant;
            regions.push_back({child->getDoubleAttribute("begin", -1.0),
                child->getDoubleAttribute("end", -1.0), kind,
                static_cast<float>(child->getDoubleAttribute("gainDb", defaultGain(kind))),
                child->getDoubleAttribute("fadeInOffset"), child->getDoubleAttribute("fadeOutOffset")});
        }
    }
    return normalize(std::move(regions));
}

} // namespace OpenTune::VocalCleanup
