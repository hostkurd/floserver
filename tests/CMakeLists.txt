add_executable(floserver_tests
    test_apache_settings.cpp
    test_app_runner.cpp
    test_backup.cpp
    test_builtin.cpp
    test_certificates.cpp
    test_downloader.cpp
    test_encoding.cpp
    test_http_curl.cpp
    test_child_ledger.cpp
    test_ipc.cpp
    test_main.cpp
    test_manifest.cpp
    test_mailpit.cpp
    test_mail_service.cpp
    test_garnet.cpp
    test_redis_service.cpp
    test_valkey.cpp
    test_linux_desktop.cpp
    test_mariadb.cpp
    test_mariadb_settings.cpp
    test_mcp_server.cpp
    test_mysql.cpp
    test_postgresql.cpp
    test_database_service.cpp
    test_data_folder.cpp
    test_ports.cpp
    test_project_config.cpp
    test_project_registry.cpp
    test_project_service.cpp
    test_protocol.cpp
    test_request_log.cpp
    test_runtime_service.cpp
    test_runtime_store.cpp
    test_service.cpp
    test_sha256.cpp
    test_php_settings.cpp
    test_phpmyadmin.cpp
    test_adminer.cpp
    test_shim.cpp
    test_integration.cpp
    test_site_plan.cpp
    test_shared_sites.cpp
    test_ui_model.cpp
    test_ui_backup.cpp
    test_ui_database.cpp
    test_ui_mail.cpp
    test_ui_redis.cpp
    test_ui_general.cpp
    test_ui_folders.cpp
    test_ui_first_run.cpp
    test_ui_project_menu.cpp
    test_ui_code_editor.cpp
    test_ui_folder_removal.cpp
    test_ui_uninstall.cpp
    test_setup_model.cpp
    test_ui_update.cpp
    test_ui_toast.cpp
    test_ui_glyphs.cpp
    test_ui_access.cpp
    test_ui_pages_access.cpp
    test_ui_settings_access.cpp
    test_ui_start_measure.cpp
    test_web_service.cpp
    test_web_settings.cpp
    test_tar.cpp
    test_app_package.cpp
    test_update_service.cpp
    test_templates.cpp
    test_version.cpp
    test_zip.cpp)
# A stand-in for Garnet (test_redis_service.cpp), where the real one can't be had.
if(NOT WIN32)
    add_executable(fake_garnet fake_garnet.cpp)
    find_package(Threads REQUIRED)
    target_link_libraries(fake_garnet PRIVATE floserver_third_party Threads::Threads)
    add_dependencies(floserver_tests fake_garnet)
    target_compile_definitions(floserver_tests PRIVATE FLOSERVER_TEST_FAKE_GARNET="$<TARGET_FILE:fake_garnet>")
endif()
# test_service.cpp runs the real floserverd; test_mcp_server.cpp the real flo mcp too.
add_dependencies(floserver_tests floserverd floserver_shim floserver_cli)
target_compile_definitions(floserver_tests PRIVATE FLOSERVER_TEST_BIN_DIR="$<TARGET_FILE_DIR:floserverd>")
target_link_libraries(floserver_tests PRIVATE floserver_core floserver_ui_model floserver_setup_model floserver_third_party floserver_monocypher floserver_miniz)
if(WIN32)
    target_link_libraries(floserver_tests PRIVATE ws2_32 crypt32)
else()
    # Certificates are checked with OpenSSL's own verifier where it's there.
    find_package(OpenSSL 3.0 COMPONENTS Crypto)
    if(OpenSSL_FOUND)
        target_link_libraries(floserver_tests PRIVATE OpenSSL::Crypto)
        target_compile_definitions(floserver_tests PRIVATE FLOSERVER_TEST_OPENSSL)
    endif()
endif()
floserver_code_rules(floserver_tests)
add_test(NAME floserver_tests COMMAND floserver_tests)
# A hung test fails after 5 minutes instead of holding CI for hours.
set_tests_properties(floserver_tests PROPERTIES TIMEOUT 300)

# The manifest tool's build logic, when the tools are built.
if(TARGET floserver_manifest_build)
    target_sources(floserver_tests PRIVATE test_manifest_build.cpp test_fetch.cpp test_go_live.cpp test_publish.cpp test_r2.cpp test_updates.cpp test_publisher_linux.cpp test_publisher_valkey.cpp test_publisher_platforms.cpp test_cleanup.cpp)
    target_link_libraries(floserver_tests PRIVATE floserver_manifest_build)
endif()
