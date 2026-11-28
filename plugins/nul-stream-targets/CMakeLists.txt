cmake_minimum_required(VERSION 3.28...3.30)

find_package(Qt6 REQUIRED Core Widgets)

add_library(nul-stream-targets MODULE)
add_library(OBS::nul-stream-targets ALIAS nul-stream-targets)

target_sources(
  nul-stream-targets
  PRIVATE
    nul-stream-targets.cpp
)

target_link_libraries(
  nul-stream-targets
  PRIVATE
    OBS::frontend-api
    OBS::libobs
    Qt::Core
    Qt::Widgets
)

set_target_properties_obs(
  nul-stream-targets
  PROPERTIES FOLDER plugins/nul-stream-targets
             PREFIX ""
             AUTOMOC ON
)
