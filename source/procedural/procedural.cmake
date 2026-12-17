# Procedural terrain core adapted from rme-procedural-generator by Sorky96
# (https://github.com/Sorky96/rme-procedural-generator, GPL-3.0-or-later).
# See docs/procedural/CREDITS.md. The core is pure C++23 (no editor types);
# the NexaMap adapter in source/procedural/nexamap_* translates it to the
# editor's map, brushes and undo history.

set(NEXAMAP_PROCEDURAL_CORE_SOURCES
	generation surface decoration reference_header semantic_map topology features feature_report
	png_writer semantic_image similarity reference_split style_profile style_fit doodad_class
	decor_context style_profile_set water_shape scale_stats settlement_stats reachability level_repair
	mountain_pass building_storey building_dungeon region_graph underground grass_patches
	candidate_score candidate_series copy_guard terrain_report terrain_preset preview_viewport
	style_history style_learning atomic_save_lock exemplar exemplar_guide
)
list(TRANSFORM NEXAMAP_PROCEDURAL_CORE_SOURCES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/source/procedural/core/")
list(TRANSFORM NEXAMAP_PROCEDURAL_CORE_SOURCES APPEND ".cpp")

add_library(nexamap_procedural_core STATIC ${NEXAMAP_PROCEDURAL_CORE_SOURCES})
target_compile_features(nexamap_procedural_core PUBLIC cxx_std_23)
target_include_directories(nexamap_procedural_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/source")
target_link_libraries(nexamap_procedural_core PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(nexamap_procedural_core PROPERTIES UNITY_BUILD OFF)
if(MSVC)
	target_compile_options(nexamap_procedural_core PRIVATE /bigobj /utf-8)
endif()

if(BUILD_TESTING)
	set(NEXAMAP_PROCEDURAL_TESTS
		core surface reachability preview_viewport region_graph settlement underground topology features scale
		style_fit candidate_score semantic_image terrain_report exemplar similarity copy_guard robustness decor
		water candidate_series style_profile semantic_map reference_header ci_smoke style_profile_set
	)
	foreach(name IN LISTS NEXAMAP_PROCEDURAL_TESTS)
		add_executable(test_procedural_${name} "${CMAKE_CURRENT_SOURCE_DIR}/tests/procedural/upstream/test_procedural_${name}.cpp")
		target_link_libraries(test_procedural_${name} PRIVATE nexamap_procedural_core nlohmann_json::nlohmann_json)
		if(MSVC)
			target_compile_options(test_procedural_${name} PRIVATE /bigobj /utf-8)
		endif()
		add_test(NAME procedural_${name} COMMAND test_procedural_${name})
	endforeach()

	set(NEXAMAP_PROCEDURAL_SCRATCH "${CMAKE_CURRENT_BINARY_DIR}/procedural-tests")
	foreach(name IN ITEMS style_learning style_history learned_shores terrain_preset)
		add_executable(test_procedural_${name} "${CMAKE_CURRENT_SOURCE_DIR}/tests/procedural/upstream/test_procedural_${name}.cpp")
		target_link_libraries(test_procedural_${name} PRIVATE nexamap_procedural_core nlohmann_json::nlohmann_json)
		if(MSVC)
			target_compile_options(test_procedural_${name} PRIVATE /bigobj /utf-8)
		endif()
	endforeach()
	add_test(NAME procedural_style_learning COMMAND test_procedural_style_learning "${NEXAMAP_PROCEDURAL_SCRATCH}/style-learning")
	add_test(NAME procedural_style_history COMMAND test_procedural_style_history "${NEXAMAP_PROCEDURAL_SCRATCH}/style-history")
	add_test(NAME procedural_learned_shores COMMAND test_procedural_learned_shores "${CMAKE_CURRENT_SOURCE_DIR}/tests/procedural/upstream/fixtures")
	add_test(NAME procedural_terrain_preset COMMAND test_procedural_terrain_preset "${CMAKE_CURRENT_SOURCE_DIR}/tests/procedural/upstream/data/presets")
	add_test(NAME procedural_learned_determinism
		COMMAND "${CMAKE_COMMAND}" "-DPROBE=$<TARGET_FILE:test_procedural_style_learning>"
			"-DPROFILE=${NEXAMAP_PROCEDURAL_SCRATCH}/learned-determinism/fixture.profile"
			-P "${CMAKE_CURRENT_SOURCE_DIR}/tests/procedural/upstream/procedural_learned_determinism.cmake")
endif()

# NexaMap adapter: maps the core's surface grids onto ProceduralMap plans and
# region samples onto the core's style learning. C++23 like the core; its
# header stays C++20 so the editor target keeps its own standard.
add_library(nexamap_procedural_bridge STATIC
	"${CMAKE_CURRENT_SOURCE_DIR}/source/procedural/nexamap_procedural_bridge.cpp"
)
target_compile_features(nexamap_procedural_bridge PRIVATE cxx_std_23)
target_include_directories(nexamap_procedural_bridge PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/source")
target_link_libraries(nexamap_procedural_bridge PRIVATE nexamap_procedural_core)
if(MSVC)
	target_compile_options(nexamap_procedural_bridge PRIVATE /bigobj /utf-8)
endif()

if(BUILD_TESTING)
	add_executable(nexamap_surface_engine_tests
		"${CMAKE_CURRENT_SOURCE_DIR}/tests/procedural/nexamap_surface_engine_tests.cpp"
		"${CMAKE_CURRENT_SOURCE_DIR}/source/procedural_map_generator.cpp"
	)
	target_compile_features(nexamap_surface_engine_tests PRIVATE cxx_std_20)
	target_link_libraries(nexamap_surface_engine_tests PRIVATE nexamap_procedural_bridge)
	if(MSVC)
		target_compile_options(nexamap_surface_engine_tests PRIVATE /utf-8)
	endif()
	add_test(NAME nexamap_surface_engine_tests COMMAND nexamap_surface_engine_tests)
endif()
