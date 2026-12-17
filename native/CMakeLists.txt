cmake_minimum_required(VERSION 3.16)
project(tiff-earth-tiles CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# GDAL development files. Default points at the conda env that already ships
# GDAL 3.11 headers + import lib + DLL; override with -DGDAL_ROOT=... or env.
if(NOT DEFINED GDAL_ROOT)
  if(DEFINED ENV{GDAL_ROOT})
    set(GDAL_ROOT "$ENV{GDAL_ROOT}")
  else()
    set(GDAL_ROOT "D:/ChatGPT/rsemb-fm-local/env/Library")
  endif()
endif()

find_path(GDAL_INCLUDE_DIR gdal_priv.h HINTS "${GDAL_ROOT}/include" REQUIRED)
find_library(GDAL_LIBRARY NAMES gdal gdal_i HINTS "${GDAL_ROOT}/lib" REQUIRED)

message(STATUS "GDAL include: ${GDAL_INCLUDE_DIR}")
message(STATUS "GDAL library: ${GDAL_LIBRARY}")

add_executable(tiff-earth-tiles
  src/main.cpp
  src/raster_service.cpp
)

target_include_directories(tiff-earth-tiles PRIVATE
  "${GDAL_INCLUDE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/vendor"
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(tiff-earth-tiles PRIVATE "${GDAL_LIBRARY}")

if(MSVC)
  target_compile_options(tiff-earth-tiles PRIVATE /W3 /utf-8 /EHsc)
  target_compile_definitions(tiff-earth-tiles PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
