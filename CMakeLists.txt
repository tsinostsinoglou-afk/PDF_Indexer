cmake_minimum_required(VERSION 3.20)
project(DocVault LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(DocVault WIN32
    src/main.cpp
    src/text_utils.cpp
    src/database.cpp
    src/pdf_ocr.cpp
    src/pdf_enhance.cpp
    src/pdf_tools.cpp
    src/pdf_text_editor.cpp
    src/mobile_scanner.cpp
    src/pdf_tools_dialog.cpp
    src/doc_parser.cpp
    src/ai_extractor.cpp
    src/indexer.cpp
    src/settings_dialog.cpp
    src/help_dialog.cpp
    src/main_window.cpp
    app.manifest
)

target_include_directories(DocVault PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/pdfium/include
)

target_compile_definitions(DocVault PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0A00
)

if(MSVC)
    target_compile_options(DocVault PRIVATE
        /W4
        /utf-8
        /EHsc
        /await:strict
        /bigobj
    )
    target_link_options(DocVault PRIVATE
        /SUBSYSTEM:WINDOWS
    )
endif()

target_link_libraries(DocVault PRIVATE
    comctl32
    gdi32
    shlwapi
    shell32
    ole32
    oleaut32
    uuid
    bcrypt
    winhttp
    winsqlite3
    windowsapp
    windowscodecs
    ws2_32
    iphlpapi
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/pdfium/lib/pdfium.dll.lib
)

add_custom_command(TARGET DocVault POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/pdfium/bin/pdfium.dll"
        "$<TARGET_FILE_DIR:DocVault>/pdfium.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/paddle_ocr_worker.py"
        "$<TARGET_FILE_DIR:DocVault>/paddle_ocr_worker.py"
)
