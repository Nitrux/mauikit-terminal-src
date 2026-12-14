project(KTerminalLib)

if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "/usr" CACHE PATH "Install path prefix" FORCE)
endif()

include_directories(${CMAKE_CURRENT_SOURCE_DIR})

find_package(KF${KF_MAJOR_VERSION} REQUIRED COMPONENTS Pty)
find_package(Qt6 REQUIRED COMPONENTS Core5Compat ShaderTools)
# Qt 6.10 and newer expose private modules through separate CMake packages.
if(Qt6_VERSION VERSION_GREATER_EQUAL 6.10)
    find_package(Qt6 REQUIRED COMPONENTS GuiPrivate ShaderToolsPrivate)
endif()
find_package(ghostty-vt 1.0.2 REQUIRED CONFIG)

# this lib uses them
add_definitions(-DHAVE_POSIX_OPENPT -DHAVE_SYS_TIME_H)
remove_definitions(-DQT_NO_SIGNALS_SLOTS_KEYWORDS)
remove_definitions(-DQT_NO_KEYWORDS)
remove_definitions(-DQT_NO_CAST_TO_ASCII)
remove_definitions(-DQT_NO_CAST_FROM_ASCII)

set(lib_SRCS

    BlockArray.cpp
    ColorScheme.cpp
    customcolorscheme.cpp
    Emulation.cpp
    Filter.cpp
    History.cpp
    HistorySearch.cpp
    KeyboardTranslator.cpp
    konsole_wcwidth.cpp
    LineBlockCharacters.cpp
    ProcessInfo.cpp
    Pty.cpp
    Screen.cpp
    ScreenWindow.cpp
    Session.cpp
    ksession.cpp
    ShellCommand.cpp
    TerminalCharacterDecoder.cpp
    TerminalDisplay.cpp
    TerminalDisplaySceneGraph.cpp
    TerminalShader.cpp
    tools.cpp
    GhosttyEmulation.cpp
    GhosttyImages.cpp)

add_library(${PROJECT_NAME} STATIC)
target_sources(${PROJECT_NAME} PRIVATE ${lib_SRCS})
qt_add_shaders(${PROJECT_NAME} terminal_image_shaders
    BATCHABLE
    PREFIX /mauikit-terminal
    FILES shaders/terminalimage.vert shaders/terminalimage.frag)

set_property(TARGET ${PROJECT_NAME} PROPERTY POSITION_INDEPENDENT_CODE ON)

target_link_libraries(${PROJECT_NAME}
    PUBLIC
    Qt${QT_MAJOR_VERSION}::Core
    Qt${QT_MAJOR_VERSION}::Quick
    Qt${QT_MAJOR_VERSION}::Gui
    Qt${QT_MAJOR_VERSION}::Widgets
    KF${KF_MAJOR_VERSION}::CoreAddons
    KF${KF_MAJOR_VERSION}::ConfigCore
    KF${QT_MAJOR_VERSION}::Pty)

target_link_libraries(${PROJECT_NAME} PUBLIC Qt::Core5Compat PRIVATE ghostty-vt::ghostty-vt Qt6::ShaderToolsPrivate Qt6::GuiPrivate)

target_include_directories(${PROJECT_NAME} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

install(DIRECTORY color-schemes DESTINATION ${KDE_INSTALL_QMLDIR}/org/mauikit/terminal)
install(DIRECTORY kb-layouts DESTINATION ${KDE_INSTALL_QMLDIR}/org/mauikit/terminal)

if(BUILD_TESTING)
    find_package(Qt6 REQUIRED COMPONENTS Test)
    add_executable(ghosttyemulationtest autotests/ghosttyemulationtest.cpp)
    target_link_libraries(ghosttyemulationtest PRIVATE KTerminalLib Qt6::Test ghostty-vt::ghostty-vt)
    target_compile_definitions(ghosttyemulationtest PRIVATE TERMINAL_KEYBOARD_DIR="${CMAKE_CURRENT_SOURCE_DIR}/kb-layouts")
    add_test(NAME ghosttyemulationtest COMMAND ghosttyemulationtest)
    add_executable(terminaldisplaytest autotests/terminaldisplaytest.cpp)
    target_link_libraries(terminaldisplaytest PRIVATE KTerminalLib Qt6::Test ghostty-vt::ghostty-vt)
    add_test(NAME terminaldisplaytest COMMAND terminaldisplaytest)
    set_tests_properties(terminaldisplaytest PROPERTIES LABELS "graphics")
    add_executable(terminalshadertest autotests/terminalshadertest.cpp)
    target_link_libraries(terminalshadertest PRIVATE KTerminalLib Qt6::Test ghostty-vt::ghostty-vt)
    add_test(NAME terminalshadertest COMMAND terminalshadertest)
    set_tests_properties(terminalshadertest PROPERTIES LABELS "graphics")
endif()
