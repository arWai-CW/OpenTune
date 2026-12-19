cmake_minimum_required(VERSION 3.22)
project(OpenTuneRealVocalRegression LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(JUCE_DIR "" CACHE PATH "JUCE source checkout")
set(ORT_INCLUDE_DIR "" CACHE PATH "ONNX Runtime C++ headers")
set(ORT_LIBRARY "" CACHE FILEPATH "ONNX Runtime CPU shared library")
if(NOT EXISTS "${JUCE_DIR}/CMakeLists.txt" OR
   NOT EXISTS "${ORT_INCLUDE_DIR}/onnxruntime_cxx_api.h" OR NOT EXISTS "${ORT_LIBRARY}")
    message(FATAL_ERROR "Set JUCE_DIR, ORT_INCLUDE_DIR and ORT_LIBRARY; see README.md")
endif()
add_subdirectory("${JUCE_DIR}" juce EXCLUDE_FROM_ALL)

set(src "${CMAKE_CURRENT_SOURCE_DIR}/../../Source")
set(notes "${src}/Utils/NoteGenerator.cpp" "${src}/Utils/PitchCurve.cpp"
          "${src}/Utils/TimeCoordinate.cpp")
set(mel "${src}/DSP/MelSpectrogram.cpp" "${src}/Utils/SimdAccelerator.cpp")
add_executable(vocal_probe probe.cpp Logger.cpp ${notes}
    "${src}/Utils/TimeGrid.cpp" "${src}/Utils/ScaleSnap.cpp"
    "${src}/Content/ContentEditCommands.cpp"
    "${src}/DSP/ResamplingManager.cpp" ${mel}
    "${src}/Inference/FCPEExtractor.cpp" "${src}/Inference/OnnxVocoderBase.cpp"
    "${src}/Inference/PCNSFHifiGANVocoder.cpp" "${src}/Reference/VocoderTimbre.cpp")
target_include_directories(vocal_probe PRIVATE "${src}" "${ORT_INCLUDE_DIR}"
    "${src}/../ThirdParty/r8brain-free-src-master")
target_compile_definitions(vocal_probe PRIVATE JUCE_USE_CURL=0 JUCE_USE_FLAC=0 JUCE_USE_OGGVORBIS=0)
target_compile_options(vocal_probe PRIVATE -ffunction-sections -fdata-sections)
target_link_options(vocal_probe PRIVATE -Wl,--gc-sections)
target_link_libraries(vocal_probe PRIVATE juce::juce_dsp "${ORT_LIBRARY}")

include(CTest)
if(BUILD_TESTING)
    add_executable(note_generator_tests ../NoteGeneratorTests.cpp ${notes})
    target_include_directories(note_generator_tests PRIVATE "${src}")
    target_compile_definitions(note_generator_tests PRIVATE JUCE_USE_CURL=0)
    target_link_libraries(note_generator_tests PRIVATE juce::juce_core)
    add_test(NAME NoteGeneratorTests COMMAND note_generator_tests)
    add_executable(mel_spectrogram_tests ../MelSpectrogramTests.cpp Logger.cpp ${mel})
    target_include_directories(mel_spectrogram_tests PRIVATE "${src}")
    target_compile_definitions(mel_spectrogram_tests PRIVATE
        JUCE_USE_CURL=0 JUCE_USE_FLAC=0 JUCE_USE_OGGVORBIS=0)
    target_link_libraries(mel_spectrogram_tests PRIVATE juce::juce_dsp)
    add_test(NAME MelSpectrogramTests COMMAND mel_spectrogram_tests)
    add_executable(vocoder_timbre_tests ../VocoderTimbreTests.cpp "${src}/Reference/VocoderTimbre.cpp")
    target_include_directories(vocoder_timbre_tests PRIVATE "${src}")
    target_compile_definitions(vocoder_timbre_tests PRIVATE
        JUCE_USE_CURL=0 JUCE_USE_FLAC=0 JUCE_USE_OGGVORBIS=0)
    target_link_libraries(vocoder_timbre_tests PRIVATE juce::juce_dsp)
    add_test(NAME VocoderTimbreTests COMMAND vocoder_timbre_tests)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME RealVocalScoringSmoke COMMAND "${Python3_EXECUTABLE}"
        -B "${CMAKE_CURRENT_SOURCE_DIR}/test_scoring.py")
endif()
