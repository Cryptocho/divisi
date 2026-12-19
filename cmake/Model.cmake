# Shared by production and standalone view builds; keep upper layers out.
function(divisi_add_model_target)
    set(model_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/..")
    if(NOT TARGET divisi_catalog_metadata)
        add_library(divisi_catalog_metadata STATIC
            "${model_root}/src/catalog/automation.cpp"
            "${model_root}/src/catalog/effects_parameters.cpp"
            "${model_root}/src/catalog/sampler_parameters.cpp"
            "${model_root}/src/catalog/synth_parameters.cpp"
        )
        add_library(divisi::catalog_metadata ALIAS divisi_catalog_metadata)
        target_include_directories(divisi_catalog_metadata PUBLIC "${model_root}/include")
        target_compile_features(divisi_catalog_metadata PUBLIC cxx_std_23)
        target_link_libraries(divisi_catalog_metadata PRIVATE nlohmann_json::nlohmann_json)
        if(CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
            target_compile_options(divisi_catalog_metadata PRIVATE -Wall -Wextra)
        endif()
    endif()
    add_library(divisi_model STATIC
        "${model_root}/src/model/model.cpp"
        "${model_root}/src/model/external.cpp"
        "${model_root}/src/model/json.cpp"
        "${model_root}/src/model/timeline_clock.cpp"
    )
    add_library(divisi::model ALIAS divisi_model)
    target_include_directories(divisi_model PUBLIC "${model_root}/include")
    target_compile_features(divisi_model PUBLIC cxx_std_23)
    target_link_libraries(divisi_model PUBLIC nlohmann_json::nlohmann_json
        divisi::catalog_metadata)
    if(CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
        target_compile_options(divisi_model PRIVATE -Wall -Wextra)
    endif()
endfunction()
