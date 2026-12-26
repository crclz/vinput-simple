find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets DBus)
find_package(LayerShellQt REQUIRED)

add_executable(overlay main.cpp)

set_target_properties(overlay PROPERTIES
  OUTPUT_NAME "vinput-ui"
  AUTOMOC ON
)

target_include_directories(overlay PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(
  overlay
  PRIVATE Qt6::Core
          Qt6::Gui
          Qt6::Widgets
          Qt6::DBus
          LayerShellQt::Interface
)

install(
  TARGETS overlay
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  COMPONENT core
)
