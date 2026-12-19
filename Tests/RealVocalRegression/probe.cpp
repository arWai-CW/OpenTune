#include "Content/ContentEditCommands.h"
#include "Content/EditableContentSnapshot.h"
#include "DSP/MelSpectrogram.h"
#include "DSP/ResamplingManager.h"
#include "Inference/FCPEExtractor.h"
#include "Inference/PCNSFHifiGANVocoder.h"
#include "Inference/VocoderPitchConditioning.h"
#include "Reference/VocoderTimbre.h"
#include "Services/ImportedClipF0Extraction.h"
#include "Utils/NoteGenerator.h"
#include "Utils/ScaleSnap.h"
#include "Utils/TuningConfig.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using namespace OpenTune;
namespace fs = std::filesystem;
constexpr int sourceRate = 48000;

std::vector<float> readPcm(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const auto bytes = in.tellg();
    if (bytes <= 0 || bytes % sizeof(float) != 0)
        throw std::runtime_error("Invalid mono float32 PCM");
    std::vector<float> audio(static_cast<size_t>(bytes) / sizeof(float));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(audio.data()), bytes);
    if (!in || !std::all_of(audio.begin(), audio.end(), [](float x) { return std::isfinite(x); }))
        throw std::runtime_error("Could not read finite PCM");
    return audio;
}

void render(VocoderInterface& vocoder, const fs::path& path, const std::vector<float>& mel,
            const PitchCurveSnapshot& curve, const std::vector<float>& f0,
            const MelSpectrogramConfig& config, int frames, Ort::RunOptions& options,
            const std::vector<float>& dry, bool preserveTimbre)
{
    const auto conditioning = makeVocoderPitchConditioning(F0Timeline::forCurve(curve), f0,
        curve.getErasedRanges(), 0.0, double(config.hopLength) / config.sampleRate, frames);
    auto audio = vocoder.synthesize(conditioning.f0, conditioning.voiced, mel.data(), mel.size(), options);
    if (preserveTimbre)
        preserveVocoderTimbre(audio, dry, conditioning.f0, conditioning.voiced,
                             config.sampleRate, config.hopLength, 0);
    if (audio.size() != static_cast<size_t>(frames * config.hopLength)
        || !std::all_of(audio.begin(), audio.end(), [](float x) { return std::isfinite(x); }))
        throw std::runtime_error("Invalid vocoder output");
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(audio.data()), audio.size() * sizeof(float));
    if (!out)
        throw std::runtime_error("Could not write render");
}
}

int main(int argc, char** argv)
try
{
    if (argc < 5 || argc % 2 == 0)
        throw std::runtime_error("Usage: vocal_probe fcpe.onnx hifigan.onnx input.f32 output-dir [input.f32 output-dir ...]");
    Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "OpenTuneRealVocal");
    Ort::SessionOptions sessions;
    sessions.SetIntraOpNumThreads(2);
    sessions.SetExecutionMode(ORT_SEQUENTIAL);
    sessions.SetGraphOptimizationLevel(ORT_ENABLE_ALL);
    Ort::RunOptions run;
    auto resampler = std::make_shared<OpenTune::ResamplingManager>();
    OpenTune::FCPEExtractor extractor(std::make_unique<Ort::Session>(env, argv[1], sessions), resampler);
    OpenTune::PCNSFHifiGANVocoder vocoder(std::make_unique<Ort::Session>(env, argv[2], sessions));
    const char* timbre = std::getenv("OPENTUNE_REGRESSION_VOCODER_TIMBRE");
    const bool preserveTimbre = timbre != nullptr && std::string_view(timbre) == "1";
    OpenTune::TuningConfig::setCurrentTuningHz(440.0f);
    for (int arg = 3; arg < argc; arg += 2) {
        const auto input = readPcm(argv[arg]);
        const fs::path output = argv[arg + 1];
        auto f0 = extractor.extractF0(input.data(), input.size(), sourceRate, run);
        auto energy = OpenTune::computeFrameEnergy(input.data(), static_cast<int>(input.size()), sourceRate,
            f0, extractor.getTargetSampleRate(), extractor.getHopSize());
        auto curve = std::make_shared<OpenTune::PitchCurve>();
        curve->setHopSize(extractor.getHopSize());
        curve->setSampleRate(extractor.getTargetSampleRate());
        curve->setOriginalF0(f0);
        curve->setOriginalEnergy(energy);
        OpenTune::EditableContentSnapshot snap;
        snap.pitchCurve = curve->getSnapshot();
        snap.originalF0State = OpenTune::OriginalF0State::Ready;
        const int count = static_cast<int>(f0.size());
        const OpenTune::NoteGeneratorParams params;
        const auto notes = OpenTune::NoteGenerator::generate(*snap.pitchCurve, 0, count, params);
        const auto plan = OpenTune::ContentEditCommands::planAutoTuneRanges(
            snap, {{0, count}}, params, OpenTune::ScaleSnapConfig{});
        if (plan)
            curve->replaceCorrectionSegments(plan->segments);
        auto corrected = f0;
        curve->getSnapshot()->forEachEffectiveF0Span(0, count, 1.0f,
            [&](int start, const float* data, int n, float ratio) {
                for (int i = 0; i < n; ++i)
                    corrected[static_cast<size_t>(start + i)] = data[i] * ratio;
            });

        OpenTune::MelSpectrogramConfig config;
        config.sampleRate = vocoder.getSampleRate();
        config.fMax = vocoder.getFMax();
        config.nMels = vocoder.getConditioningBins();
        const int length = static_cast<int>(std::llround(input.size() * double(config.sampleRate) / sourceRate));
        const int frames = (length + config.hopLength - 1) / config.hopLength;
        const auto pcm = resampler->resampleRange(input.data(), input.size(), sourceRate,
            config.sampleRate, 0, 0, frames * config.hopLength);
        const auto mel = OpenTune::computeLogMelSpectrogram(pcm.data(), static_cast<int>(pcm.size()), frames, config);
        if (!mel.ok())
            throw std::runtime_error(mel.error().fullMessage());
        fs::create_directories(output);
        render(vocoder, output / "original.f32", mel.value(), *snap.pitchCurve, f0, config, frames, run,
               pcm, preserveTimbre);
        render(vocoder, output / "tuned.f32", mel.value(), *snap.pitchCurve, corrected, config, frames, run,
               pcm, preserveTimbre);
        std::ofstream csv(output / "notes.csv");
        csv << std::setprecision(10) << "start,end,hz\n";
        for (const auto& note : notes)
            csv << note.startTime << ',' << note.endTime << ',' << note.pitch << '\n';
        csv.close();
        if (!csv)
            throw std::runtime_error("Could not write notes");
    }
    return 0;
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
