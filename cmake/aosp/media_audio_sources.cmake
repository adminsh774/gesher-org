# The audio engine's sources and platform libraries, per platform. Shared by
# cmake/aosp/media.cmake and the Darwin link check (tests/mac/media-link), so the
# Darwin media build links without any probe compile line carrying sources.
# Expects ${_media} (compat/media).
if(APPLE)
  set(GESHER_MEDIA_AUDIO_SOURCES
    ${_media}/audio/engine.cc
    ${_media}/audio/shared_state.cc
    ${_media}/audio/sink_file.cc
    ${_media}/audio/sink_coreaudio.cc
    # Audio input (media3, ADR 0059): AUHAL.
    ${_media}/audio/capture.cc
    ${_media}/audio/capture_coreaudio.cc
    # Device enumeration and routing (slice 4).
    ${_media}/audio/devices.cc
    ${_media}/audio/devices_coreaudio.cc)
  set(GESHER_MEDIA_AUDIO_PLATFORM_LIBS
    "-framework AudioToolbox" "-framework CoreAudio" "-framework CoreFoundation")
else()
  set(GESHER_MEDIA_AUDIO_SOURCES
    ${_media}/audio/engine.cc
    ${_media}/audio/shared_state.cc
    ${_media}/audio/sink_file.cc
    ${_media}/audio/sink_wasapi.cc
    ${_media}/audio/wasapi_sink.cc
    # Audio input (media3, ADR 0059).
    ${_media}/audio/capture.cc
    ${_media}/audio/capture_wasapi.cc)
  set(GESHER_MEDIA_AUDIO_PLATFORM_LIBS ole32 uuid)
endif()
