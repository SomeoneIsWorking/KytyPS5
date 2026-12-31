# kyty_gpu: the renderer as a shared module for a relinked PS5 executable (Linux, ELF).
# The game imports each graphics NID by name; NIDs are not C identifiers, so each one is an
# assembler forwarder to the bridge's kyty_gpu_nid_<index>, and a version script exports only
# those, the two bridge entry points, what the public headers declare and the AgcDriver host calls.

enable_language(ASM)

# Headers whose default-visibility functions native code finds by name (dlsym).
set(KYTY_GPU_PUBLIC_HEADERS kytyGpuCpReplay.h kytyGpuDrawPacket.h kytyGpuOptions.h kytyGpuSceneDepth.h)

# libSceAgcDriver NIDs the games import that forward to bridge host calls.
set(KYTY_GPU_HOST_NIDS "doCCHPPfxkI=KytyGpuAstroHdr" "KMphJjTcNgk=KytyGpuAstroToneMapPeak")

function(kyty_gpu_module_exports nids_file out_asm out_map)
	file(STRINGS "${nids_file}" rows REGEX "^KYTY_GPU_NID\\(")
	set(asm ".text\n")
	set(map "{\n  global:\n    KytyGpuGetApi;\n    KytyGpuGetNid;\n")
	foreach(header IN LISTS KYTY_GPU_PUBLIC_HEADERS)
		set(header "${KYTY_SOURCE_DIR}/hybrid/${header}")
		set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${header}")
		file(STRINGS "${header}" declarations REGEX "visibility\\(\"default\"\\)")
		foreach(declaration IN LISTS declarations)
			if(NOT declaration MATCHES "(KytyGpu[A-Za-z0-9]+)\\(")
				message(FATAL_ERROR "kyty_gpu: no function name in ${header}: ${declaration}")
			endif()
			string(APPEND map "    ${CMAKE_MATCH_1};\n")
		endforeach()
	endforeach()
	foreach(row IN LISTS rows)
		if(NOT row MATCHES "^KYTY_GPU_NID\\(([0-9]+), \"([^\"]+)\", \"([^\"]+)\"")
			message(FATAL_ERROR "kyty_gpu: unreadable NID row: ${row}")
		endif()
		set(index "${CMAKE_MATCH_1}")
		set(nid "${CMAKE_MATCH_2}")
		# Kernel memory NIDs go through KytyGpuGetNid; exporting them would shadow libkernel's.
		if(CMAKE_MATCH_3 STREQUAL "libkernel.prx")
			continue()
		endif()
		string(APPEND asm ".globl \"${nid}\"\n.type \"${nid}\", @function\n\"${nid}\":\n    jmp kyty_gpu_nid_${index}\n")
		string(APPEND map "    \"${nid}\";\n")
	endforeach()
	foreach(pair IN LISTS KYTY_GPU_HOST_NIDS)
		string(REPLACE "=" ";" pair "${pair}")
		list(GET pair 0 nid)
		list(GET pair 1 function)
		string(APPEND asm ".globl \"${nid}\"\n.type \"${nid}\", @function\n\"${nid}\":\n    jmp ${function}\n")
		string(APPEND map "    \"${nid}\";\n")
	endforeach()
	string(APPEND asm ".section .note.GNU-stack,\"\",@progbits\n")
	string(APPEND map "  local:\n    *;\n};\n")
	file(CONFIGURE OUTPUT "${out_asm}" CONTENT "${asm}" @ONLY)
	file(CONFIGURE OUTPUT "${out_map}" CONTENT "${map}" @ONLY)
endfunction()

function(add_kyty_gpu_module sources link_libraries include_dirs)
	set(nids_file "${KYTY_SOURCE_DIR}/hybrid/kytyGpuNids.inc")
	set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${nids_file}")
	set(asm "${PROJECT_BINARY_DIR}/kytyGpuNids.s")
	set(map "${PROJECT_BINARY_DIR}/kyty_gpu.map")
	kyty_gpu_module_exports("${nids_file}" "${asm}" "${map}")
	add_library(kyty_gpu SHARED ${sources} "${KYTY_SOURCE_DIR}/hybrid/kytyGpuBridge.cpp"
		"${KYTY_SOURCE_DIR}/hybrid/kytyGpuCpReplay.cpp"
		"${KYTY_SOURCE_DIR}/hybrid/kytyGpuDrawPacket.cpp"
		"${KYTY_SOURCE_DIR}/hybrid/kytyGpuOptions.cpp"
		"${KYTY_SOURCE_DIR}/hybrid/kytyGpuSceneDepth.cpp"
		"${KYTY_SOURCE_DIR}/hybrid/padMotionRelay.cpp" "${asm}")
	set_target_properties(kyty_gpu PROPERTIES PREFIX "" LINK_DEPENDS "${map}")
	target_link_libraries(kyty_gpu PRIVATE ${link_libraries} ${CMAKE_DL_LIBS})
	target_include_directories(kyty_gpu PRIVATE ${include_dirs})
	target_link_options(kyty_gpu PRIVATE "LINKER:--version-script=${map}" "LINKER:--no-undefined")
	if(NOT KYTY_CP_DIAGNOSTICS)
		target_compile_definitions(kyty_gpu PRIVATE KYTY_CP_DIAGNOSTICS=0)
	endif()
	if(UNIX AND NOT APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
		# The module already needs static TLS (DF_STATIC_TLS: it loads with the program), so its
		# thread_locals are read from the thread pointer instead of through __tls_get_addr.
		target_compile_options(kyty_gpu PRIVATE -ftls-model=initial-exec)
	endif()
	if(KYTY_EMULATOR_IPO)
		set_property(TARGET kyty_gpu PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
	endif()
	# Command-processor replay host (graphics/guest_gpu/capture/cpReplay.h). It links kyty_gpu.so:
	# the module's static TLS only fits when it loads with the program.
	add_executable(kyty_cp_replay "${KYTY_SOURCE_DIR}/hybrid/cpReplayHost.cpp")
	target_include_directories(kyty_cp_replay PRIVATE "${KYTY_SOURCE_DIR}")
	target_link_libraries(kyty_cp_replay PRIVATE kyty_gpu)
	set_target_properties(kyty_cp_replay PROPERTIES BUILD_RPATH "$ORIGIN")
endfunction()
