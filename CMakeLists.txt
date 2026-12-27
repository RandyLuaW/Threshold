cmake_minimum_required(VERSION 3.21)

project(Threshold
    VERSION 1.0.4
    LANGUAGES CXX ASM_MASM
)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Static CRT to match LoadingFlow.dll and avoid MSVC runtime redistributable dependencies.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

find_package(CommonLibSSE CONFIG REQUIRED)
find_package(Threads REQUIRED)

# Build the x64 entry once. CommonLibSSE exports MSVC-only options that
# must not be forwarded to MASM.
add_library(CellRetention OBJECT src/CellRetention.asm)

add_library(${PROJECT_NAME} SHARED
    src/SkyPass.h
    src/DoorClip.h
    src/DoorClip.cpp
    src/DoorwayCull.h
    $<TARGET_OBJECTS:CellRetention>
    src/Config.h
    src/Config.cpp
    src/MenuSettings.h
    src/MenuSettings.cpp
    src/PortalMenu.h
    src/PortalMenu.cpp
    src/DoorGeometry.h
    src/DoorSwing.h
    src/FrameClip.h
    src/DoorGeometry.cpp
    src/Hooks.h
    src/Hooks.cpp
    src/LoadingFlowBridge.h
    src/LoadingFlowBridge.cpp
    src/LightBudget.h
    src/LightScene.h
    src/LightScene.cpp
    src/MotionProbe.h
    src/MotionProbe.cpp
    src/MotionReadback.h
    src/MotionReadback.cpp
    src/MotionSlots.h
    src/ColdStatics.h
    src/SceneryTrace.h
    src/AttachmentTrace.h
    src/BorrowedRecovery.h
    src/Drawbridge.h
    src/FeatureData.h
    src/WeatherPolicy.h
    src/WeatherPreview.h
    src/WeatherPreview.cpp
    src/NativeRenderLite.h
    src/NativeRenderLite.cpp
    src/NpcWalk.h
    src/NpcDoor.h
    src/NpcDoor.cpp
    src/RemoteCellLite.h
    src/RemoteCellLite.cpp
    src/SeamlessTravel.h
    src/SeamlessTravel.cpp
    src/Scanner.h
    src/Scanner.cpp
    src/DoorSwitch.h
    src/CityGate.h
    src/GateRecovery.h
    src/GateFallback.h
    src/GatePreview.h
    src/InteriorActors.h
    src/PreviewPhysics.h
    src/VerticalDoor.h
    src/GateVisibility.h
    src/GateDistance.h
    src/GateDistance.cpp
    src/CityGateRuntime.h
    src/main.cpp
)

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_definitions(${PROJECT_NAME} PRIVATE
    THRESHOLD_VERSION_STR="1.0.4"
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

target_link_libraries(${PROJECT_NAME} PRIVATE
    CommonLibSSE::CommonLibSSE
    Threads::Threads
    d3d11
    dxguid
    version
)

if (MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE
        "$<$<COMPILE_LANGUAGE:CXX>:/W4;/permissive-;/utf-8;/experimental:deterministic>"
    )
    target_compile_options(${PROJECT_NAME} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/pathmap:${CMAKE_SOURCE_DIR}=S:/proj>")
    if (CLIBSSE_SRC)
        target_compile_options(${PROJECT_NAME} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/pathmap:${CLIBSSE_SRC}=S:/clib>")
    endif ()

    set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "ProgramDatabase")
    target_link_options(${PROJECT_NAME} PRIVATE /DEBUG:FULL /OPT:REF /OPT:ICF /PDBALTPATH:${PROJECT_NAME}.pdb)
endif ()

set_target_properties(${PROJECT_NAME} PROPERTIES
    PREFIX ""
)

# Offline verification only. This executable never ships in the mod.
add_executable(MotionReadbackTest EXCLUDE_FROM_ALL tests/ReadbackTest.cpp src/MotionReadback.cpp src/MotionProbe.cpp)
target_include_directories(MotionReadbackTest PRIVATE src)
target_compile_definitions(MotionReadbackTest PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(MotionReadbackTest PRIVATE d3d11 spdlog::spdlog)
if (MSVC)
    target_compile_options(MotionReadbackTest PRIVATE /utf-8 /W4 /permissive-)
endif ()

add_executable(PortalMenuTest EXCLUDE_FROM_ALL tests/PortalMenuTest.cpp src/MenuSettings.cpp src/Config.cpp)
target_include_directories(PortalMenuTest PRIVATE src)
target_compile_definitions(PortalMenuTest PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX THRESHOLD_VERSION_STR="offline")
target_link_libraries(PortalMenuTest PRIVATE spdlog::spdlog)
if (MSVC)
    target_compile_options(PortalMenuTest PRIVATE /utf-8 /W4 /permissive-)
endif ()

add_executable(FrameClipTest EXCLUDE_FROM_ALL tests/FrameClipTest.cpp)
target_include_directories(FrameClipTest PRIVATE src)
target_compile_options(FrameClipTest PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/utf-8;/W4;/permissive->")

add_executable(DoorSwingTest EXCLUDE_FROM_ALL tests/DoorSwingTest.cpp)
target_include_directories(DoorSwingTest PRIVATE src)
target_compile_options(DoorSwingTest PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/utf-8;/W4;/permissive->")

add_executable(NpcWalkTest EXCLUDE_FROM_ALL tests/NpcWalkTest.cpp)
target_include_directories(NpcWalkTest PRIVATE src)
target_compile_options(NpcWalkTest PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/utf-8;/W4;/permissive->")

add_executable(ThresholdRenderTest EXCLUDE_FROM_ALL tests/ThresholdRenderTest.cpp src/DoorClip.cpp $<TARGET_OBJECTS:CellRetention>)
target_include_directories(ThresholdRenderTest PRIVATE src)
target_compile_definitions(ThresholdRenderTest PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(ThresholdRenderTest PRIVATE d3d11 d3dcompiler dxguid version)
target_compile_options(ThresholdRenderTest PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/utf-8;/W4;/permissive->")
