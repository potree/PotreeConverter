# LASzip 3.5.0 (Apache License 2.0), https://github.com/LASzip/LASzip
# 
# Unmodified upstream sources, but with a reduced CMakeLists that builds a single static library.
# Static linking is required: The COPC writer uses internal classes (LASwritePoint, ...)
# that are not part of LASzip's exported C API.

cmake_minimum_required(VERSION 3.16)

project(LASzip LANGUAGES CXX)

file(GLOB source_files CONFIGURE_DEPENDS
	"src/*.hpp"
	"src/*.cpp"
	"*.h"
)

# legacy files that upstream doesn't build either
list(FILTER source_files EXCLUDE REGEX ".*/(laszipper|lasunzipper)\\.cpp$")

add_library(laszip STATIC ${source_files})
target_compile_features(laszip PRIVATE cxx_std_17)

target_include_directories(laszip PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_compile_definitions(laszip PRIVATE
	LASZIPDLL_EXPORTS # Builds the variant for the C API. Does not affect static linking.
	_CRT_SECURE_NO_DEPRECATE
	_CRT_SECURE_NO_WARNINGS
	_CRT_NONSTDC_NO_WARNING
	_SCL_SECURE_NO_WARNINGS
	NOMINMAX
	WIN32_LEAN_AND_MEAN
	UNORDERED
	HAVE_UNORDERED_MAP=1
)
