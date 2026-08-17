# The bundle format and the recording-name whitelist are compiled in rather
# than restated here. wivrnctl is the thing that joins a take's two halves, so
# it has to agree with the compositor about what a bundle's files are called and
# with the headset about which names may be asked for -- and the only way to
# agree with a rule is to use it. Both are plain C++ with no clock, no
# filesystem and no dependencies, so this costs the CLI nothing.
add_executable(wivrnctl
	main.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/../../common/hypxr_take_bundle.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/../../common/hypxr_recording_name.cpp
)
set_target_properties(wivrnctl PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/server)
target_include_directories(wivrnctl PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../common)
target_link_libraries(wivrnctl PRIVATE CLI11::CLI11 PkgConfig::SYSTEMD)

install(TARGETS wivrnctl)
