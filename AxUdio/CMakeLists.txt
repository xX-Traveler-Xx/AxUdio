cmake_minimum_required(VERSION 3.15)
project(AxUdio CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Должно стоять ДО add_library, иначе не действует
if(MSVC)
    add_compile_options(/utf-8)
endif()

add_library(AxUdioEngine SHARED
    AxUdioCore.h
    AxUdioSO.cpp
    AxUdioZxZipl.cpp
    AxUdioDek.cpp
    AxUdioBitrate.cpp
    AxUdioPipeline.cpp
    AxAudioxx.cpp
    AxUdioDashboard.h
    AxUdioHttpServer.cpp)

# Вот эта строка обязана быть для DLL на Windows:
target_compile_definitions(AxUdioEngine PRIVATE AXUDIO_EXPORTS)

# Только то, что уже есть в самой системе
if(ANDROID)
    # нужен minSdk / ANDROID_PLATFORM не ниже 28
    target_link_libraries(AxUdioEngine aaudio mediandk log)
elseif(WIN32)
    target_link_libraries(AxUdioEngine winmm ws2_32 mfplat mfreadwrite mfuuid shlwapi shell32 ole32)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(AxUdioEngine Threads::Threads ${CMAKE_DL_LIBS})
endif()
