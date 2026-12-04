file(GLOB vad_sources "webrtc/common_audio/vad/*.c" "webrtc/common_audio/signal_processing/*.c")
idf_component_register(SRCS "voice_gate.c" ${vad_sources} INCLUDE_DIRS "." REQUIRES pthread)
target_compile_definitions(${COMPONENT_LIB} PRIVATE WEBRTC_POSIX)
target_compile_options(${COMPONENT_LIB} PRIVATE -fwrapv)
