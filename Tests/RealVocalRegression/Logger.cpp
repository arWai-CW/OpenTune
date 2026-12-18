#include "Utils/AppLogger.h"

namespace OpenTune {
void AppLogger::log(const juce::String&) {}
void AppLogger::info(const juce::String&) {}
void AppLogger::warn(const juce::String& message) { juce::Logger::writeToLog(message); }
void AppLogger::error(const juce::String& message) { juce::Logger::writeToLog(message); }
void AppLogger::logNoThrow(const juce::String&) noexcept {}
}
