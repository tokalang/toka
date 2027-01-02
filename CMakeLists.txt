cmake_minimum_required(VERSION 3.13)

if(APPLE)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum OS X deployment version" FORCE)
    # Suppress warnings from ld when linking LLVM binaries built for newer macOS versions
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,-w")
endif()

project(TokaCompiler VERSION 0.22.0 LANGUAGES C CXX)
include(GNUInstallDirs)
include(CTest)
# Keep ordinary reconfiguration on the version declared above.  A cached
# default here previously left an existing build tree reporting an older
# candidate after the source version changed.  Packaging and release jobs may
# still supply an explicit label through the separate override.
set(TOKA_RELEASE_VERSION_OVERRIDE "" CACHE STRING
    "Optional version string reported by an explicitly labeled release build")
set(TOKA_VERSION_STRING "${TokaCompiler_VERSION}")
if(NOT TOKA_RELEASE_VERSION_OVERRIDE STREQUAL "")
    set(TOKA_VERSION_STRING "${TOKA_RELEASE_VERSION_OVERRIDE}")
endif()

# Version Control Info
find_package(Git)
if(GIT_FOUND)
    # Get the commit count for build number
    execute_process(
        COMMAND ${GIT_EXECUTABLE} rev-list --count HEAD
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE TOKA_BUILD_NUMBER
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    
    # Get the latest commit hash
    execute_process(
        COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE TOKA_COMMIT_HASH
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
else()
    set(TOKA_BUILD_NUMBER 0)
    set(TOKA_COMMIT_HASH "unknown")
endif()

# Determine Target Triple
if(LLVM_DEFAULT_TARGET_TRIPLE)
    set(TOKA_TARGET_TRIPLE "${LLVM_DEFAULT_TARGET_TRIPLE}")
else()
    set(TOKA_TARGET_TRIPLE "${CMAKE_SYSTEM_PROCESSOR}-${CMAKE_SYSTEM_NAME}")
endif()

# Configure the Version header
configure_file(
    ${CMAKE_SOURCE_DIR}/include/toka/Version.h.in
    ${CMAKE_BINARY_DIR}/include/toka/Version.h
)

set(TOKA_GENERATED_MODULE_DIR "${CMAKE_BINARY_DIR}/generated")
set(TOKA_GENERATED_RELEASE_VERSION_MODULE
    "${TOKA_GENERATED_MODULE_DIR}/toka_build/release_version.tk")
file(MAKE_DIRECTORY "${TOKA_GENERATED_MODULE_DIR}/toka_build")
configure_file(
    ${CMAKE_SOURCE_DIR}/tools/release_version.tk.in
    ${TOKA_GENERATED_RELEASE_VERSION_MODULE}
    @ONLY
)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Output executables to build/bin instead of build/src/
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# Setup Homebrew path detection for macOS (Apple Silicon & Intel Mac)
if(APPLE)
    # Dynamically query system Homebrew prefix
    execute_process(
        COMMAND brew --prefix
        OUTPUT_VARIABLE HOMEBREW_PREFIX
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    # Inject dynamically if found
    if(HOMEBREW_PREFIX)
        list(APPEND CMAKE_PREFIX_PATH "${HOMEBREW_PREFIX}")
    endif()
    # Statically append standard fallback locations for safety
    list(APPEND CMAKE_PREFIX_PATH "/opt/homebrew" "/usr/local")
endif()

# Find LLVM 20 intelligently
if(NOT LLVM_DIR)
    if(APPLE)
        # Check dynamic or standard Homebrew locations for LLVM 20
        if(HOMEBREW_PREFIX AND EXISTS "${HOMEBREW_PREFIX}/opt/llvm@20/lib/cmake/llvm")
            set(LLVM_DIR "${HOMEBREW_PREFIX}/opt/llvm@20/lib/cmake/llvm")
        elseif(EXISTS "/opt/homebrew/opt/llvm@20/lib/cmake/llvm")
            set(LLVM_DIR "/opt/homebrew/opt/llvm@20/lib/cmake/llvm")
        elseif(EXISTS "/usr/local/opt/llvm@20/lib/cmake/llvm")
            set(LLVM_DIR "/usr/local/opt/llvm@20/lib/cmake/llvm")
        endif()
    elseif(WIN32)
        if(EXISTS "C:/msys64/mingw64/lib/cmake/llvm")
            set(LLVM_DIR "C:/msys64/mingw64/lib/cmake/llvm")
        elseif(EXISTS "C:/Program Files/LLVM/lib/cmake/llvm")
            set(LLVM_DIR "C:/Program Files/LLVM/lib/cmake/llvm")
        endif()
    else()
        # Fallback to standard Ubuntu APT locations since this was the original explicitly set path
        set(LLVM_DIR "/usr/lib/llvm-20/lib/cmake/llvm")
    endif()
endif()
find_package(LLVM REQUIRED CONFIG)

message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION}")
message(STATUS "Using LLVMConfig.cmake in: ${LLVM_DIR}")

# Find LLD 20 intelligently
if(NOT LLD_DIR)
    if(APPLE)
        if(HOMEBREW_PREFIX AND EXISTS "${HOMEBREW_PREFIX}/opt/lld@20/lib/cmake/lld")
            set(LLD_DIR "${HOMEBREW_PREFIX}/opt/lld@20/lib/cmake/lld")
        elseif(EXISTS "/opt/homebrew/opt/lld@20/lib/cmake/lld")
            set(LLD_DIR "/opt/homebrew/opt/lld@20/lib/cmake/lld")
        elseif(EXISTS "/usr/local/opt/lld@20/lib/cmake/lld")
            set(LLD_DIR "/usr/local/opt/lld@20/lib/cmake/lld")
        endif()
    elseif(WIN32)
        if(EXISTS "C:/msys64/mingw64/lib/cmake/lld")
            set(LLD_DIR "C:/msys64/mingw64/lib/cmake/lld")
        endif()
    endif()
endif()

if(LLD_DIR)
    find_package(LLD REQUIRED CONFIG)
    message(STATUS "Found LLD ${LLD_PACKAGE_VERSION}")
    include_directories(${LLD_INCLUDE_DIRS})
endif()

include_directories(${LLVM_INCLUDE_DIRS})
separate_arguments(LLVM_DEFS NATIVE_COMMAND ${LLVM_DEFINITIONS})
add_definitions(${LLVM_DEFS})

include_directories(${CMAKE_BINARY_DIR}/include ${CMAKE_SOURCE_DIR}/include)

if(BUILD_TESTING)
    add_executable(toka_result_independence tests/ResultIndependence.cpp)
    target_link_libraries(toka_result_independence PRIVATE toka_frontend)
    add_test(NAME toka_result_independence COMMAND toka_result_independence)
    add_executable(toka_initializer_source_provenance tests/InitializerSourceProvenance.cpp)
    target_link_libraries(toka_initializer_source_provenance PRIVATE toka_frontend)
    add_test(NAME toka_initializer_source_provenance COMMAND toka_initializer_source_provenance)
    add_executable(toka_permission_syntax tests/PermissionSyntax.cpp)
    target_link_libraries(toka_permission_syntax PRIVATE toka_frontend)
    add_test(NAME toka_permission_syntax COMMAND toka_permission_syntax)
    add_executable(toka_dyn_trait_type tests/DynTraitType.cpp)
    target_link_libraries(toka_dyn_trait_type PRIVATE toka_frontend)
    add_test(NAME toka_dyn_trait_type COMMAND toka_dyn_trait_type)
    add_executable(toka_typesyntax_canonicalization
        tests/TypeSyntaxCanonicalization.cpp)
    add_executable(toka_canonical_declaration_witness
        tests/CanonicalDeclarationWitness.cpp)
    add_executable(toka_semantic_manifest_envelope
        tests/SemanticManifestEnvelope.cpp)
    add_executable(toka_semantic_manifest_attestation
        tests/SemanticManifestAttestation.cpp)
    add_executable(toka_semantic_dependency_closure
        tests/SemanticDependencyClosure.cpp)
    add_executable(toka_place_state_fact
        tests/PlaceStateFact.cpp)
    add_executable(toka_pal_borrow_receipt tests/PALBorrowReceipt.cpp)
    target_link_libraries(toka_pal_borrow_receipt PRIVATE toka_frontend)
    add_test(NAME toka_pal_borrow_receipt COMMAND toka_pal_borrow_receipt)
    add_executable(toka_nominal_shape_id
        tests/NominalShapeId.cpp)
    add_executable(toka_handle_grammar_classifier
        tests/HandleGrammarClassifierTest.cpp)
    add_executable(toka_semantic_model_scaffold
        tests/SemanticModelScaffold.cpp)
    add_executable(toka_explicit_cede_plan
        tests/ExplicitCedePlan.cpp)
    add_executable(toka_direct_call_observation
        tests/DirectCallObservation.cpp)
    add_executable(toka_authority_facts
        tests/AuthorityFacts.cpp)
    add_executable(toka_pure_nominal_overload_probe
        tests/PureNominalOverloadProbe.cpp)
    target_include_directories(toka_typesyntax_canonicalization PRIVATE
        ${CMAKE_SOURCE_DIR}/include)
    target_include_directories(toka_canonical_declaration_witness PRIVATE
        ${CMAKE_SOURCE_DIR}/include)
    target_include_directories(toka_semantic_manifest_envelope PRIVATE
        ${CMAKE_SOURCE_DIR}/include)
    target_include_directories(toka_semantic_manifest_attestation PRIVATE
        ${CMAKE_SOURCE_DIR}/include)
    target_include_directories(toka_semantic_dependency_closure PRIVATE
        ${CMAKE_SOURCE_DIR}/include)
    target_include_directories(toka_place_state_fact PRIVATE
        ${CMAKE_SOURCE_DIR}/include)
    target_include_directories(toka_nominal_shape_id PRIVATE
        ${CMAKE_SOURCE_DIR}/include)
    target_include_directories(toka_handle_grammar_classifier PRIVATE
        ${CMAKE_SOURCE_DIR}/include)
    target_include_directories(toka_semantic_model_scaffold PRIVATE
        ${CMAKE_SOURCE_DIR}/include)
    target_include_directories(toka_explicit_cede_plan PRIVATE
        ${CMAKE_SOURCE_DIR}/include)
    target_include_directories(toka_direct_call_observation PRIVATE
        ${CMAKE_SOURCE_DIR}/include)
    target_include_directories(toka_authority_facts PRIVATE
        ${CMAKE_SOURCE_DIR}/include)
    target_include_directories(toka_pure_nominal_overload_probe PRIVATE
        ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME toka_typesyntax_canonicalization
        COMMAND toka_typesyntax_canonicalization)
    add_test(NAME toka_canonical_declaration_witness
        COMMAND toka_canonical_declaration_witness)
    add_test(NAME toka_semantic_manifest_envelope
        COMMAND toka_semantic_manifest_envelope)
    add_test(NAME toka_semantic_manifest_attestation
        COMMAND toka_semantic_manifest_attestation)
    add_test(NAME toka_semantic_dependency_closure
        COMMAND toka_semantic_dependency_closure)
    add_test(NAME toka_place_state_fact
        COMMAND toka_place_state_fact)
    add_test(NAME toka_nominal_shape_id
        COMMAND toka_nominal_shape_id)
    add_test(NAME toka_handle_grammar_classifier
        COMMAND toka_handle_grammar_classifier)
    add_test(NAME toka_semantic_model_scaffold
        COMMAND toka_semantic_model_scaffold)
    add_test(NAME toka_explicit_cede_plan
        COMMAND toka_explicit_cede_plan)
    add_test(NAME toka_direct_call_observation
        COMMAND toka_direct_call_observation)
    add_test(NAME toka_authority_facts
        COMMAND toka_authority_facts)
    add_test(NAME toka_pure_nominal_overload_probe
        COMMAND toka_pure_nominal_overload_probe)
endif()

add_subdirectory(src)

if(BUILD_TESTING)
    add_executable(toka_raw_allocation_ancestry tests/RawAllocationAncestry.cpp)
    target_link_libraries(toka_raw_allocation_ancestry PRIVATE toka_frontend)
    target_include_directories(toka_raw_allocation_ancestry PRIVATE ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME toka_raw_allocation_ancestry
        COMMAND toka_raw_allocation_ancestry ${CMAKE_SOURCE_DIR}/lib)
    add_executable(toka_native_sync_closed_payload tests/NativeSyncClosedPayload.cpp)
    target_link_libraries(toka_native_sync_closed_payload PRIVATE toka_frontend)
    target_include_directories(toka_native_sync_closed_payload PRIVATE ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME toka_native_sync_closed_payload COMMAND toka_native_sync_closed_payload)
    add_executable(toka_native_sync_factory_flow tests/NativeSyncFactoryFlow.cpp)
    target_link_libraries(toka_native_sync_factory_flow PRIVATE toka_frontend)
    target_include_directories(toka_native_sync_factory_flow PRIVATE ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME toka_native_sync_factory_flow
        COMMAND toka_native_sync_factory_flow ${CMAKE_SOURCE_DIR}/lib)
    target_link_libraries(toka_typesyntax_canonicalization PRIVATE toka_frontend)
    target_link_libraries(toka_canonical_declaration_witness PRIVATE toka_frontend)
    target_link_libraries(toka_semantic_manifest_envelope PRIVATE toka_frontend)
    target_link_libraries(toka_semantic_manifest_attestation PRIVATE toka_frontend)
    target_link_libraries(toka_semantic_dependency_closure PRIVATE toka_frontend)
    target_link_libraries(toka_nominal_shape_id PRIVATE toka_frontend)
    target_link_libraries(toka_handle_grammar_classifier PRIVATE toka_frontend)
    target_link_libraries(toka_explicit_cede_plan PRIVATE toka_frontend)
    target_link_libraries(toka_direct_call_observation PRIVATE toka_frontend)
    target_link_libraries(toka_authority_facts PRIVATE toka_frontend)
    target_link_libraries(toka_pure_nominal_overload_probe PRIVATE toka_frontend)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME toka_test_i1_preview
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/scripts/test_toka_test_i1.py)
        add_test(NAME toka_test_i2a_supervision
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/scripts/test_toka_test_i2a.py)
        add_test(NAME toka_test_i2b_report
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/scripts/test_toka_test_i2b.py)
        add_test(NAME toka_call_transfer_shadow_m1
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_call_transfer_shadow_m1.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_generic_body_call_qualification_stage0
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_generic_body_call_qualification_stage0.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_stage0_codegen_authority
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_stage0_codegen_authority.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_stage1_explicit_caller_cede
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_stage1_explicit_caller_cede.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_rc14_call_argument_address
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_rc14_call_argument_address.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_memory_contract_preparation
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_memory_contract_preparation.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_stage1_method_parameter_cede
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_stage1_method_parameter_cede.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_dyn_trait_semantics
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_dyn_trait_semantics.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_dyn_trait_replay
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_dyn_trait_replay.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_dyn_trait_codegen
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_dyn_trait_codegen.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_stage1_dynamic_trait_parameter_cede
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_stage1_dynamic_trait_parameter_cede.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_stage1_indirect_parameter_cede
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_stage1_indirect_parameter_cede.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_rc13_negative_purposes
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_rc13_negative_purposes.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_member_reference_entry
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_member_reference_entry.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_nominal_alias_identity
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_nominal_alias_identity.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_dyn_fn_binding_lifecycle
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_dyn_fn_binding_lifecycle.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_stage1_return_source
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_stage1_return_source.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_stage1_return_matrix
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_stage1_return_matrix.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_stage1_standalone_cede
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_stage1_standalone_cede.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_stage1_binding_transfer
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_stage1_binding_transfer.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_binding_b1_default_args
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_binding_b1_default_args.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_binding_b1_scalar_view
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_binding_b1_scalar_view.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_binding_b1_propagation
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_binding_b1_propagation.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_binding_b2_arena
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_binding_b2_arena.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_binding_b3_static_return
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_binding_b3_static_return.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_str_match_expr_0181
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_str_match_expr_0181.py
                --build-dir ${CMAKE_BINARY_DIR})
        set_tests_properties(toka_str_match_expr_0181 PROPERTIES TIMEOUT 300)
        add_test(NAME toka_b6_recorded_slots
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_b6_recorded_slots.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_json_flat_document
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_json_flat_document.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_json_document_parser
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_json_document.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_json_recovery
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_json_recovery.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_yaml_document
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_yaml_document.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_integration_diagnostic_purposes
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_integration_diagnostic_purposes.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_permission_positions
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/scripts/test_permission_positions.py --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_permission_operations
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/scripts/test_permission_operations.py --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_permission_views
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/scripts/test_permission_views.py --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_whole_value_generics
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/scripts/test_whole_value_generics.py --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_generic_recursion
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/scripts/test_generic_recursion.py --build-dir ${CMAKE_BINARY_DIR})
        set_tests_properties(toka_generic_recursion PROPERTIES TIMEOUT 180)
        add_test(NAME toka_permission_native_literals
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/scripts/test_permission_native_literals.py --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_permission_net_regression
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/scripts/test_permission_net_regression.py --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_rc13_semver_thread_migration
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/scripts/test_rc13_semver_thread_migration.py --build-dir ${CMAKE_BINARY_DIR})
        set_tests_properties(toka_rc13_semver_thread_migration PROPERTIES TIMEOUT 240 RESOURCE_LOCK rc13_legacy_tcp_ports)
        add_test(NAME toka_channel_storage
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/scripts/test_channel_storage.py --build-dir ${CMAKE_BINARY_DIR})
        set_tests_properties(toka_channel_storage PROPERTIES TIMEOUT 240)
        add_test(NAME toka_rc13_legacy_threads
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/scripts/test_rc13_legacy_threads.py --build-dir ${CMAKE_BINARY_DIR})
        set_tests_properties(toka_rc13_legacy_threads PROPERTIES TIMEOUT 240)
        add_test(NAME toka_empty_fn_return
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_empty_fn_return.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_ring_library
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_ring_library.py
                --build-dir ${CMAKE_BINARY_DIR})
        if(APPLE)
            add_test(NAME toka_network_value_adapters
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_network_value_adapters.py
                    --build-dir ${CMAKE_BINARY_DIR})
        endif()
        add_test(NAME toka_json_factory_values
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_json_factory_values.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_rc13_wait_copy_safety
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_rc13_wait_copy_safety.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_task_result_projection
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_task_result_projection.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_build_metadata
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_build_metadata.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_toml_template
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_toml_template.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_callable_shadow
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_callable_shadow.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_rc13_tail_contracts
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_rc13_tail_contracts.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_rc13_replay_boundaries
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_rc13_replay_boundaries.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_source_hidden_execution
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_source_hidden_execution.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_byte_buffer_results
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_byte_buffer_results.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_json_leaf_factories
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_json_leaf_factories.py
                --build-dir ${CMAKE_BINARY_DIR} --section core)
        add_test(NAME toka_json_leaf_entries
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_json_leaf_factories.py
                --build-dir ${CMAKE_BINARY_DIR} --section entries)
        add_test(NAME toka_json_leaf_static_error
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_json_leaf_factories.py
                --build-dir ${CMAKE_BINARY_DIR} --section static-error)
        add_test(NAME toka_binding_b4_enum_copy
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_binding_b4_enum_copy.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_binding_b5_hashmap_scalar
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_binding_b5_hashmap_scalar.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_binding_b5_hashmap_clone
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_binding_b5_hashmap_clone.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_binding_b6_managed
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_binding_b6_managed.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_binding_b6_iterator_domains
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_binding_b6_iterator_domains.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_shared_aggregate_handoff
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_shared_aggregate_handoff.py
                --build-dir ${CMAKE_BINARY_DIR})
        if(UNIX)
            add_test(NAME toka_thread_handoff_adapter
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_thread_handoff_adapter.py
                    --llvm-config ${LLVM_TOOLS_BINARY_DIR}/llvm-config)
            set_tests_properties(toka_thread_handoff_adapter PROPERTIES TIMEOUT 90)
            # Source qualification links the independently tested POSIX runtime.
            add_test(NAME toka_thread_handoff_source
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_thread_handoff_source.py
                    --build-dir ${CMAKE_BINARY_DIR})
            add_test(NAME toka_public_thread_responsibility_subset
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_std_thread_handoff.py
                    --build-dir ${CMAKE_BINARY_DIR})
            set_tests_properties(toka_public_thread_responsibility_subset PROPERTIES TIMEOUT 180)
            add_test(NAME toka_std_sync_storage_subset
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_std_sync_storage.py
                    --build-dir ${CMAKE_BINARY_DIR})
            set_tests_properties(toka_std_sync_storage_subset PROPERTIES TIMEOUT 90)
            add_test(NAME toka_public_thread_sync_closeout
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_public_thread_sync_closeout.py
                    --build-dir ${CMAKE_BINARY_DIR})
            set_tests_properties(toka_public_thread_sync_closeout PROPERTIES TIMEOUT 180)
            add_test(NAME toka_datafile_thread_lease
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_datafile_thread_lease.py
                    --build-dir ${CMAKE_BINARY_DIR})
            # This driver runs many compiler subprocesses; macOS x64 needs
            # headroom for the complete suite while each subprocess keeps its
            # own shorter timeout.
            set_tests_properties(toka_datafile_thread_lease PROPERTIES TIMEOUT 300)
            add_test(NAME toka_shared_parameter_abi
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_shared_parameter_abi.py
                    --build-dir ${CMAKE_BINARY_DIR})
            set_tests_properties(toka_shared_parameter_abi PROPERTIES TIMEOUT 180)
            add_test(NAME toka_native_sync_adapters
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_native_sync_adapters.py
                    --build-dir ${CMAKE_BINARY_DIR})
            set_tests_properties(toka_native_sync_adapters PROPERTIES TIMEOUT 180)
            add_test(NAME toka_native_sync_factory_plans
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_native_sync_factory_plans.py
                    --build-dir ${CMAKE_BINARY_DIR})
            set_tests_properties(toka_native_sync_factory_plans PROPERTIES TIMEOUT 180)
            add_test(NAME toka_native_sync_public_owner
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_native_sync_public_owner.py
                    --build-dir ${CMAKE_BINARY_DIR})
            set_tests_properties(toka_native_sync_public_owner PROPERTIES TIMEOUT 240)
            add_test(NAME toka_native_sync_composite
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_native_sync_composite.py
                    --build-dir ${CMAKE_BINARY_DIR})
            set_tests_properties(toka_native_sync_composite PROPERTIES TIMEOUT 180)
            add_test(NAME toka_native_sync_managed_slot
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_native_sync_managed_slot.py
                    --build-dir ${CMAKE_BINARY_DIR})
            set_tests_properties(toka_native_sync_managed_slot PROPERTIES TIMEOUT 240)
            add_test(NAME toka_native_sync_witness
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_native_sync_witness.py
                    --build-dir ${CMAKE_BINARY_DIR})
            set_tests_properties(toka_native_sync_witness PROPERTIES TIMEOUT 240)
            add_test(NAME toka_native_sync_rw_unlock
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_native_sync_rw_unlock.py
                    --build-dir ${CMAKE_BINARY_DIR})
            set_tests_properties(toka_native_sync_rw_unlock PROPERTIES TIMEOUT 300)
        endif()
        add_test(NAME toka_negative_harness_termination
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_negative_harness_termination.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_context_receiver_handoff
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_context_receiver_handoff.py
                --build-dir ${CMAKE_BINARY_DIR})
        set_tests_properties(toka_context_receiver_handoff PROPERTIES TIMEOUT 240)
        add_test(NAME toka_reference_domains
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_reference_domains.py
                --build-dir ${CMAKE_BINARY_DIR})
        set_tests_properties(toka_reference_domains PROPERTIES TIMEOUT 240)
        add_test(NAME toka_vec_reference_domains
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_vec_reference_domains.py
                --build-dir ${CMAKE_BINARY_DIR})
        set_tests_properties(toka_vec_reference_domains PROPERTIES TIMEOUT 240)
        add_test(NAME toka_csv_flat_records
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_csv_flat_records.py
                --build-dir ${CMAKE_BINARY_DIR})
        # These suites run many independent compiler invocations serially.
        # Their per-invocation timeouts and all assertions remain unchanged.
        set_tests_properties(toka_csv_flat_records PROPERTIES TIMEOUT 480)
        add_test(NAME toka_csv_new_initializer
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_csv_new_initializer.py
                --build-dir ${CMAKE_BINARY_DIR})
        set_tests_properties(toka_csv_new_initializer PROPERTIES TIMEOUT 480)
        add_test(NAME toka_raw_take_frontend
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_raw_take_frontend.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_unsafe_raw_construction
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_unsafe_raw_construction.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_windows_pal_write_capability
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_windows_pal_write_capability.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_fz3_diagnostics
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_fz3_diagnostics.py)
        add_test(NAME toka_module_input_io
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_module_input_io.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_string_buffer_migration
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_string_buffer_migration.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_stage1_vec_pop
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_stage1_vec_pop.py
                --build-dir ${CMAKE_BINARY_DIR})
        foreach(section compile runtime)
            add_test(NAME toka_unsafe_container_production_${section}
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/scripts/test_unsafe_container_boundary_probe.py
                    --build-dir ${CMAKE_BINARY_DIR} --mode production
                    --section ${section}
                    --timing-output ${CMAKE_BINARY_DIR}/unsafe-container-probe-${section}.jsonl)
            set_tests_properties(toka_unsafe_container_production_${section}
                PROPERTIES TIMEOUT 300)
        endforeach()
        # Intel hosted measurement: 293 serial compiler invocations took 637s,
        # with a 4.52s maximum. Keep each invocation's 60s limit and allow
        # headroom for the complete compile collection on slower runners.
        set_tests_properties(toka_unsafe_container_production_compile
            PROPERTIES TIMEOUT 900)
        add_test(NAME toka_receiver_poststate_tki
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_receiver_poststate_tki.py
                --build-dir ${CMAKE_BINARY_DIR})
        set_tests_properties(toka_receiver_poststate_tki PROPERTIES TIMEOUT 180)
        add_test(NAME toka_enum_payload_cleanup
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_enum_payload_cleanup.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_binding_value_dependencies
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_binding_value_dependencies.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_non_call_transfer_shadow_stage0
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_non_call_transfer_shadow_stage0.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_direct_call_observation_d3a
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_direct_call_observation_d3a.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_pure_nominal_overload_probe_d4a
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_pure_nominal_overload_probe_d4a.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_authority_facts_m1b2a
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_authority_facts_m1b2a.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_signature_driven_cede_direct
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_signature_driven_cede_direct.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_signature_driven_cede_method_static
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_signature_driven_cede_method_static.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_signature_driven_cede_callable_indirect
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_signature_driven_cede_callable_indirect.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_signature_driven_cede_multi_atomic
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_signature_driven_cede_multi_atomic.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_signature_driven_cede_remaining_routes
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_signature_driven_cede_remaining_routes.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_cede_obligation_evidence_v2
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_cede_obligation_evidence_v2.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_method_chain_consistency
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_method_chain_consistency.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_for_alias_chain
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_for_alias_chain.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_slab_chain
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_slab_chain.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_task_lifetime_escape
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_task_lifetime_escape.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_scoped_borrowed_tasks
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_scoped_borrowed_tasks.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_compositional_convergence
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_compositional_convergence.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_018_stage1_verification
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_018_stage1_verification.py
                --build-dir ${CMAKE_BINARY_DIR})
        add_test(NAME toka_019_encap_visibility
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_019_stage2_visibility_sema.py
                --build-dir ${CMAKE_BINARY_DIR})
        set_tests_properties(toka_019_encap_visibility PROPERTIES TIMEOUT 300)
        add_test(NAME toka_raw_pointer_unsafe_0201
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_raw_pointer_unsafe_0201.py
                --build-dir ${CMAKE_BINARY_DIR})
        set_tests_properties(toka_raw_pointer_unsafe_0201 PROPERTIES TIMEOUT 300)
        add_test(NAME toka_colon_ascription_0210
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_colon_ascription_0210.py
                --build-dir ${CMAKE_BINARY_DIR})
        set_tests_properties(toka_colon_ascription_0210 PROPERTIES TIMEOUT 300)
        set(_toka_compiler_driven_tests
            toka_call_transfer_shadow_m1
            toka_generic_body_call_qualification_stage0
            toka_stage0_codegen_authority
            toka_stage1_explicit_caller_cede
            toka_stage1_method_parameter_cede
            toka_stage1_dynamic_trait_parameter_cede
            toka_stage1_indirect_parameter_cede
            toka_dyn_fn_binding_lifecycle
            toka_stage1_return_source
            toka_stage1_return_matrix
            toka_stage1_standalone_cede
            toka_stage1_binding_transfer
            toka_non_call_transfer_shadow_stage0
            toka_direct_call_observation_d3a
            toka_pure_nominal_overload_probe_d4a
            toka_authority_facts_m1b2a
            toka_signature_driven_cede_direct
            toka_signature_driven_cede_method_static
            toka_signature_driven_cede_callable_indirect
            toka_signature_driven_cede_multi_atomic
            toka_signature_driven_cede_remaining_routes
            toka_cede_obligation_evidence_v2
            toka_method_chain_consistency
            toka_for_alias_chain
            toka_task_lifetime_escape
            toka_scoped_borrowed_tasks
            toka_compositional_convergence
            toka_018_stage1_verification
            toka_019_encap_visibility
            toka_raw_pointer_unsafe_0201
            toka_colon_ascription_0210)
        set_tests_properties(${_toka_compiler_driven_tests} PROPERTIES
            ENVIRONMENT "TOKA_LIB=${CMAKE_SOURCE_DIR}/lib")
    endif()
endif()

# Build the native runtime and the user-facing tools into one SDK layout.  The
# compiler must be built first because the remaining tools are written in Toka.
find_package(OpenSSL QUIET)

if(OpenSSL_FOUND)
    get_filename_component(OPENSSL_LIB_DIR "${OPENSSL_SSL_LIBRARY}" DIRECTORY)
    target_compile_definitions(tokac PRIVATE TOKA_OPENSSL_LIB_DIR="${OPENSSL_LIB_DIR}")
    target_compile_definitions(tokac PRIVATE TOKA_HAS_OPENSSL=1)
    message(STATUS "OpenSSL found; TLS backend enabled")
else()
    message(STATUS "OpenSSL not found; TLS backend disabled (non-TLS builds remain supported)")
endif()

set(OPENSSL_CFLAGS "")
if(OpenSSL_FOUND)
    list(APPEND OPENSSL_CFLAGS "-DTOKA_HAS_OPENSSL=1")
    if(OPENSSL_INCLUDE_DIR)
        list(APPEND OPENSSL_CFLAGS "-I${OPENSSL_INCLUDE_DIR}")
    endif()
endif()

set(TOKA_RUNTIME_OBJECT
    "${CMAKE_BINARY_DIR}/lib/sys/toka_rt${CMAKE_C_OUTPUT_EXTENSION}")
add_custom_command(
    OUTPUT "${TOKA_RUNTIME_OBJECT}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/lib/sys"
    COMMAND ${CMAKE_C_COMPILER} ${OPENSSL_CFLAGS} -c "${CMAKE_SOURCE_DIR}/lib/sys/toka_rt.c"
            -o "${TOKA_RUNTIME_OBJECT}"
    DEPENDS "${CMAKE_SOURCE_DIR}/lib/sys/toka_rt.c"
            "${CMAKE_SOURCE_DIR}/lib/sys/toka_thread_handoff_v1.c"
            "${CMAKE_SOURCE_DIR}/lib/sys/toka_thread_handoff_v1.h"
            "${CMAKE_SOURCE_DIR}/lib/sys/toka_native_sync_layout.h"
    VERBATIM
)

if(BUILD_TESTING)
    find_package(Threads REQUIRED)
    set(TOKA_RUNTIME_PLATFORM_LIBS "")
    if(WIN32)
        list(APPEND TOKA_RUNTIME_PLATFORM_LIBS ws2_32 bcrypt)
    endif()
    add_executable(toka_async_terminal_publisher
        tests/AsyncTerminalPublisher.c
        lib/sys/toka_rt.c)
    add_executable(toka_async_cold_cancel_cleanup
        tests/AsyncColdCancelCleanup.c
        lib/sys/toka_rt.c)
    add_executable(toka_async_result_disposition
        tests/AsyncResultDisposition.c
        lib/sys/toka_rt.c)
    add_executable(toka_async_suspend_rollback
        tests/AsyncSuspendRollback.c
        lib/sys/toka_rt.c)
    add_executable(toka_async_completion_subscription
        tests/AsyncCompletionSubscription.c
        lib/sys/toka_rt.c)
    add_executable(toka_async_queue_publication
        tests/AsyncQueuePublication.c
        lib/sys/toka_rt.c)
    add_executable(toka_async_identity_exhaustion
        tests/AsyncIdentityExhaustion.c
        lib/sys/toka_rt.c)
    add_executable(toka_async_task_io_cancel_reactor_cleanup
        tests/AsyncTaskIoCancelReactorCleanup.c
        lib/sys/toka_rt.c)
    target_link_libraries(toka_async_terminal_publisher PRIVATE Threads::Threads ${TOKA_RUNTIME_PLATFORM_LIBS})
    target_link_libraries(toka_async_cold_cancel_cleanup PRIVATE Threads::Threads ${TOKA_RUNTIME_PLATFORM_LIBS})
    target_link_libraries(toka_async_result_disposition PRIVATE Threads::Threads ${TOKA_RUNTIME_PLATFORM_LIBS})
    target_link_libraries(toka_async_suspend_rollback PRIVATE Threads::Threads ${TOKA_RUNTIME_PLATFORM_LIBS})
    target_link_libraries(toka_async_completion_subscription PRIVATE Threads::Threads ${TOKA_RUNTIME_PLATFORM_LIBS})
    target_link_libraries(toka_async_queue_publication PRIVATE Threads::Threads ${TOKA_RUNTIME_PLATFORM_LIBS})
    target_link_libraries(toka_async_identity_exhaustion PRIVATE Threads::Threads ${TOKA_RUNTIME_PLATFORM_LIBS})
    target_link_libraries(toka_async_task_io_cancel_reactor_cleanup PRIVATE Threads::Threads ${TOKA_RUNTIME_PLATFORM_LIBS})
    target_compile_definitions(toka_async_queue_publication
        PRIVATE TOKA_RUNTIME_TESTING=1)
    target_compile_definitions(toka_async_identity_exhaustion
        PRIVATE TOKA_RUNTIME_TESTING=1)
    target_compile_definitions(toka_async_terminal_publisher
        PRIVATE TOKA_RUNTIME_TESTING=1)
    target_compile_definitions(toka_async_result_disposition
        PRIVATE TOKA_RUNTIME_TESTING=1)
    target_compile_definitions(toka_async_suspend_rollback
        PRIVATE TOKA_RUNTIME_TESTING=1)
    target_compile_definitions(toka_async_completion_subscription
        PRIVATE TOKA_RUNTIME_TESTING=1)
    target_compile_definitions(toka_async_task_io_cancel_reactor_cleanup
        PRIVATE TOKA_RUNTIME_TESTING=1)
    if(OpenSSL_FOUND)
        target_compile_definitions(toka_async_terminal_publisher PRIVATE TOKA_HAS_OPENSSL=1)
        target_compile_definitions(toka_async_cold_cancel_cleanup PRIVATE TOKA_HAS_OPENSSL=1)
        target_compile_definitions(toka_async_result_disposition PRIVATE TOKA_HAS_OPENSSL=1)
        target_compile_definitions(toka_async_suspend_rollback PRIVATE TOKA_HAS_OPENSSL=1)
        target_compile_definitions(toka_async_completion_subscription PRIVATE TOKA_HAS_OPENSSL=1)
        target_compile_definitions(toka_async_queue_publication PRIVATE TOKA_HAS_OPENSSL=1)
        target_compile_definitions(toka_async_identity_exhaustion PRIVATE TOKA_HAS_OPENSSL=1)
        target_compile_definitions(toka_async_task_io_cancel_reactor_cleanup PRIVATE TOKA_HAS_OPENSSL=1)
        if(OPENSSL_INCLUDE_DIR)
            target_include_directories(toka_async_terminal_publisher PRIVATE
                ${OPENSSL_INCLUDE_DIR})
            target_include_directories(toka_async_cold_cancel_cleanup PRIVATE
                ${OPENSSL_INCLUDE_DIR})
            target_include_directories(toka_async_result_disposition PRIVATE
                ${OPENSSL_INCLUDE_DIR})
            target_include_directories(toka_async_suspend_rollback PRIVATE
                ${OPENSSL_INCLUDE_DIR})
            target_include_directories(toka_async_completion_subscription PRIVATE
                ${OPENSSL_INCLUDE_DIR})
            target_include_directories(toka_async_queue_publication PRIVATE
                ${OPENSSL_INCLUDE_DIR})
            target_include_directories(toka_async_identity_exhaustion PRIVATE
                ${OPENSSL_INCLUDE_DIR})
            target_include_directories(toka_async_task_io_cancel_reactor_cleanup PRIVATE
                ${OPENSSL_INCLUDE_DIR})
        endif()
        target_link_libraries(toka_async_terminal_publisher PRIVATE
            OpenSSL::SSL OpenSSL::Crypto)
        target_link_libraries(toka_async_cold_cancel_cleanup PRIVATE
            OpenSSL::SSL OpenSSL::Crypto)
        target_link_libraries(toka_async_result_disposition PRIVATE
            OpenSSL::SSL OpenSSL::Crypto)
        target_link_libraries(toka_async_suspend_rollback PRIVATE
            OpenSSL::SSL OpenSSL::Crypto)
        target_link_libraries(toka_async_completion_subscription PRIVATE
            OpenSSL::SSL OpenSSL::Crypto)
        target_link_libraries(toka_async_queue_publication PRIVATE
            OpenSSL::SSL OpenSSL::Crypto)
        target_link_libraries(toka_async_identity_exhaustion PRIVATE
            OpenSSL::SSL OpenSSL::Crypto)
        target_link_libraries(toka_async_task_io_cancel_reactor_cleanup PRIVATE
            OpenSSL::SSL OpenSSL::Crypto)
    endif()
    add_test(NAME toka_async_terminal_publisher
        COMMAND toka_async_terminal_publisher)
    add_test(NAME toka_async_cold_cancel_cleanup
        COMMAND toka_async_cold_cancel_cleanup)
    add_test(NAME toka_async_result_disposition
        COMMAND toka_async_result_disposition)
    add_test(NAME toka_async_suspend_rollback
        COMMAND toka_async_suspend_rollback)
    add_test(NAME toka_async_completion_subscription
        COMMAND toka_async_completion_subscription)
    add_test(NAME toka_async_queue_publication
        COMMAND toka_async_queue_publication)
    add_test(NAME toka_async_identity_exhaustion
        COMMAND toka_async_identity_exhaustion)
    add_test(NAME toka_async_task_io_cancel_reactor_cleanup
        COMMAND toka_async_task_io_cancel_reactor_cleanup)
    add_test(NAME toka_g2_framed_transport_directed
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/test_g2_framed_transport.py
            --build-dir ${CMAKE_BINARY_DIR})
    set_tests_properties(toka_g2_framed_transport_directed PROPERTIES
        TIMEOUT 180
        ENVIRONMENT "TOKA_LIB=${CMAKE_SOURCE_DIR}/lib")
endif()

file(GLOB_RECURSE TOKA_TOOL_AND_LIBRARY_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/tools/toka/*.tk"
    "${CMAKE_SOURCE_DIR}/tools/tokafmt/*.tk"
    "${CMAKE_SOURCE_DIR}/lib/*.tk")

set(TOKA_MANAGER "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/toka${CMAKE_EXECUTABLE_SUFFIX}")
set(TOKA_FORMATTER "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/tokafmt${CMAKE_EXECUTABLE_SUFFIX}")

add_custom_command(
    OUTPUT "${TOKA_MANAGER}"
    COMMAND ${CMAKE_COMMAND} -E env "TOKA_LIB=${CMAKE_SOURCE_DIR}/lib"
            $<TARGET_FILE:tokac> --workspace-node toka-tools-v1
            --workspace-root "${CMAKE_SOURCE_DIR}" -I "${CMAKE_SOURCE_DIR}/lib"
            -I "${TOKA_GENERATED_MODULE_DIR}"
            -I "${CMAKE_SOURCE_DIR}/tools/toka"
            "${CMAKE_SOURCE_DIR}/tools/toka/src/main.tk"
            "${TOKA_RUNTIME_OBJECT}" -o "${TOKA_MANAGER}" -O3
    DEPENDS tokac "${TOKA_RUNTIME_OBJECT}"
            "${TOKA_GENERATED_RELEASE_VERSION_MODULE}"
            ${TOKA_TOOL_AND_LIBRARY_SOURCES}
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    VERBATIM
)
add_custom_command(
    OUTPUT "${TOKA_FORMATTER}"
    COMMAND ${CMAKE_COMMAND} -E env "TOKA_LIB=${CMAKE_SOURCE_DIR}/lib"
            $<TARGET_FILE:tokac> --workspace-node toka-tools-v1
            --workspace-root "${CMAKE_SOURCE_DIR}" -I "${CMAKE_SOURCE_DIR}/lib"
            -I "${TOKA_GENERATED_MODULE_DIR}"
            -I "${CMAKE_SOURCE_DIR}/tools/tokafmt"
            "${CMAKE_SOURCE_DIR}/tools/tokafmt/src/main.tk"
            "${TOKA_RUNTIME_OBJECT}" -o "${TOKA_FORMATTER}" -O3
    DEPENDS tokac "${TOKA_RUNTIME_OBJECT}"
            "${TOKA_GENERATED_RELEASE_VERSION_MODULE}"
            ${TOKA_TOOL_AND_LIBRARY_SOURCES}
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    VERBATIM
)
add_custom_target(toka-tools ALL
    DEPENDS "${TOKA_MANAGER}" "${TOKA_FORMATTER}")
add_dependencies(toka-tools tokalsp)

install(TARGETS tokac tokalsp RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(PROGRAMS
    "${TOKA_MANAGER}"
    "${TOKA_FORMATTER}"
    DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(DIRECTORY "${CMAKE_SOURCE_DIR}/lib/"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/toka/lib"
    PATTERN "*.o" EXCLUDE
    PATTERN "*.obj" EXCLUDE
    PATTERN "*.pyc" EXCLUDE
    PATTERN "__pycache__" EXCLUDE
    PATTERN "toolchain/toka_build.py" EXCLUDE)
install(FILES "${TOKA_RUNTIME_OBJECT}"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/toka/lib/sys")
install(PROGRAMS "${CMAKE_SOURCE_DIR}/tools/scripts/toka_build.py"
                 "${CMAKE_SOURCE_DIR}/tools/scripts/semantic_diff_preview.py"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/toka/lib/toolchain")
install(DIRECTORY "${CMAKE_SOURCE_DIR}/examples/dyn_dispatch"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/toka/examples")
install(FILES docs/compatibility_0.22.md docs/semantic_evidence_v1.md
              docs/semantic_evidence_v2.md docs/release_notes_v0.22.0.md
    DESTINATION "${CMAKE_INSTALL_DATADIR}/toka/docs")
install(FILES schemas/toka.semantic-evidence.v1.schema.json
              schemas/toka.semantic-evidence-view.v1.schema.json
              schemas/toka.semantic-evidence.v2.schema.json
              schemas/toka.semantic-evidence-view.v2.schema.json
    DESTINATION "${CMAKE_INSTALL_DATADIR}/toka/schemas")
install(FILES README.md README_zh.md LICENSE
              "${CMAKE_SOURCE_DIR}/docs/ai_completion_card.md"
    DESTINATION "${CMAKE_INSTALL_DOCDIR}")
