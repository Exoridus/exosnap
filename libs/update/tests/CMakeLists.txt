# libs/update/tests/CMakeLists.txt

exosnap_add_gtest(
    NAME    update_semver_tests
    SOURCES test_update_semver.cpp
    LIBRARIES exosnap::update
)

exosnap_add_gtest(
    NAME    update_flow_state_tests
    SOURCES test_update_flow_state.cpp
    LIBRARIES exosnap::update
)

exosnap_add_gtest(
    NAME    update_signature_tests
    SOURCES test_update_signature.cpp
    LIBRARIES exosnap::update
)

exosnap_add_gtest(
    NAME    update_guard_tests
    SOURCES test_update_guard.cpp
    LIBRARIES exosnap::update
)

exosnap_add_gtest(
    NAME    update_manifest_tests
    SOURCES test_update_manifest.cpp
    LIBRARIES exosnap::update
)

exosnap_add_gtest(
    NAME    test_zip_extract
    SOURCES test_zip_extract.cpp
    LIBRARIES exosnap::update exosnap_miniz
)

exosnap_add_gtest(
    NAME    test_http_download
    SOURCES test_http_download.cpp
    LIBRARIES exosnap::update
)

exosnap_add_gtest(
    NAME    test_url_utils
    SOURCES test_url_utils.cpp
    LIBRARIES exosnap::update
)

exosnap_add_gtest(
    NAME    test_install_mode_classify
    SOURCES test_install_mode_classify.cpp
    LIBRARIES exosnap::update
)

exosnap_add_gtest(
    NAME    test_install_record_selection
    SOURCES test_install_record_selection.cpp
    LIBRARIES exosnap::update
)

exosnap_add_gtest(
    NAME    test_install_registry
    SOURCES test_install_registry.cpp
    LIBRARIES exosnap::update
)

exosnap_add_gtest(
    NAME    test_msi_registration
    SOURCES test_msi_registration.cpp
    LIBRARIES exosnap::update
)

exosnap_add_gtest(
    NAME    test_release_locator
    SOURCES test_release_locator.cpp
    LIBRARIES exosnap::update
)

exosnap_add_gtest(
    NAME    test_swap_engine
    SOURCES test_swap_engine.cpp
    LIBRARIES exosnap::update
)

exosnap_add_gtest(
    NAME    test_update_checker
    SOURCES test_update_checker.cpp
    LIBRARIES exosnap::update
)

exosnap_add_gtest(
    NAME    test_distribution_context
    SOURCES test_distribution_context.cpp
    LIBRARIES exosnap::update
)
