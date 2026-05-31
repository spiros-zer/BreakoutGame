cmake_minimum_required(VERSION 3.22.1)

project("breakout")

add_library(
    breakout
    SHARED
    game_engine.cpp
)

find_library(log-lib log)

target_link_libraries(
    breakout
    ${log-lib}
)
