# [AK] Find ZStd
# Find the native ZStd includes and library.
#
# ZSTD_INCLUDE_DIR - Where to find zstd.h.
# ZSTD_LIBRARY     - The library file to use for ZStd.
# ZSTD_FOUND       - True if ZStd found.
#
# If ZStd isn't installed, its source code is downloaded and built together
# with Zandronum. In this case, ZSTD_LIBRARY is the name of a CMake target.

IF ( ZSTD_INCLUDE_DIR AND ZSTD_LIBRARY )
	# Already in cache, be silent.
	SET( ZSTD_FIND_QUIETLY TRUE )
ENDIF ( ZSTD_INCLUDE_DIR AND ZSTD_LIBRARY )

FIND_PATH( ZSTD_INCLUDE_DIR NAMES zstd.h )

# [SB] zstd is the normal library name on linux
FIND_LIBRARY( ZSTD_LIBRARY NAMES libzstd_static zstd )
MARK_AS_ADVANCED( CLEAR ZSTD_LIBRARY ZSTD_INCLUDE_DIR )

IF ( NOT ZSTD_INCLUDE_DIR OR NOT ZSTD_LIBRARY )
	# Don't use a version older than 1.6.0 here, 1.5.1 to 1.5.7 are affected by CVE-2026-124851.
	SET( ZAN_ZSTD_VERSION 1.6.0 )
	SET( ZAN_ZSTD_SHA256 "2ba599ae2a257976278e7e71e998433a387bfd18aa7b78678229fd5d84f5e9b8" )
	SET( ZAN_ZSTD_URL "https://github.com/facebook/zstd/releases/download/v${ZAN_ZSTD_VERSION}/zstd-${ZAN_ZSTD_VERSION}.tar.gz" )
	SET( ZAN_ZSTD_ARCHIVE "${CMAKE_BINARY_DIR}/zstd-${ZAN_ZSTD_VERSION}.tar.gz" )
	SET( ZAN_ZSTD_DIR "${CMAKE_BINARY_DIR}/zstd-${ZAN_ZSTD_VERSION}" )

	SET( ZAN_ZSTD_CURRENT_SHA256 "" )
	IF ( EXISTS "${ZAN_ZSTD_ARCHIVE}" )
		FILE( SHA256 "${ZAN_ZSTD_ARCHIVE}" ZAN_ZSTD_CURRENT_SHA256 )
	ENDIF ( EXISTS "${ZAN_ZSTD_ARCHIVE}" )

	IF ( NOT ZAN_ZSTD_CURRENT_SHA256 STREQUAL ZAN_ZSTD_SHA256 )
		MESSAGE( STATUS "ZStd: not installed, downloading version ${ZAN_ZSTD_VERSION}..." )
		FILE( DOWNLOAD "${ZAN_ZSTD_URL}" "${ZAN_ZSTD_ARCHIVE}" STATUS ZAN_ZSTD_DOWNLOAD_STATUS )

		LIST( GET ZAN_ZSTD_DOWNLOAD_STATUS 0 ZAN_ZSTD_DOWNLOAD_ERROR_CODE )
		IF ( ZAN_ZSTD_DOWNLOAD_ERROR_CODE )
			MESSAGE( FATAL_ERROR "ZStd: download failed. Reason: ${ZAN_ZSTD_DOWNLOAD_STATUS}\n"
						"ZStd: Install ZStd, or set ZSTD_INCLUDE_DIR and ZSTD_LIBRARY by hand." )
		ENDIF ( ZAN_ZSTD_DOWNLOAD_ERROR_CODE )

		FILE( SHA256 "${ZAN_ZSTD_ARCHIVE}" ZAN_ZSTD_CURRENT_SHA256 )
		IF ( NOT ZAN_ZSTD_CURRENT_SHA256 STREQUAL ZAN_ZSTD_SHA256 )
			MESSAGE( FATAL_ERROR "ZStd: the downloaded file has a different hash:\n"
						"ZStd:    valid:      ${ZAN_ZSTD_SHA256}\n"
						"ZStd:    downloaded: ${ZAN_ZSTD_CURRENT_SHA256}" )
		ENDIF ( NOT ZAN_ZSTD_CURRENT_SHA256 STREQUAL ZAN_ZSTD_SHA256 )
	ENDIF ( NOT ZAN_ZSTD_CURRENT_SHA256 STREQUAL ZAN_ZSTD_SHA256 )

	IF ( NOT EXISTS "${ZAN_ZSTD_DIR}/lib/zstd.h" )
		# Only extract what's needed. The tests contain symbolic links, which can't always be created on Windows.
		EXECUTE_PROCESS( COMMAND "${CMAKE_COMMAND}" -E tar xzf "${ZAN_ZSTD_ARCHIVE}" "zstd-${ZAN_ZSTD_VERSION}/lib"
			WORKING_DIRECTORY "${CMAKE_BINARY_DIR}" )
	ENDIF ( NOT EXISTS "${ZAN_ZSTD_DIR}/lib/zstd.h" )

	FILE( GLOB ZAN_ZSTD_SOURCES
		"${ZAN_ZSTD_DIR}/lib/common/*.c"
		"${ZAN_ZSTD_DIR}/lib/compress/*.c"
		"${ZAN_ZSTD_DIR}/lib/decompress/*.c" )
	IF ( NOT ZAN_ZSTD_SOURCES )
		MESSAGE( FATAL_ERROR "ZStd: could not extract ${ZAN_ZSTD_ARCHIVE}" )
	ENDIF ( NOT ZAN_ZSTD_SOURCES )

	ADD_LIBRARY( zan_zstd STATIC ${ZAN_ZSTD_SOURCES} )
	# The include directories of Zandronum must not be used for this.
	SET_TARGET_PROPERTIES( zan_zstd PROPERTIES
		INCLUDE_DIRECTORIES "${ZAN_ZSTD_DIR}/lib"
		COMPILE_DEFINITIONS "ZSTD_DISABLE_ASM=1;ZSTD_LEGACY_SUPPORT=0" )

	# These hide the cached results from above.
	SET( ZSTD_INCLUDE_DIR "${ZAN_ZSTD_DIR}/lib" )
	SET( ZSTD_LIBRARY zan_zstd )
ENDIF ( NOT ZSTD_INCLUDE_DIR OR NOT ZSTD_LIBRARY )

# Handle the QUIETLY and REQUIRED arguments and set ZSTD_FOUND to TRUE if 
# all listed variables are TRUE.
INCLUDE( FindPackageHandleStandardArgs )
FIND_PACKAGE_HANDLE_STANDARD_ARGS( ZStd DEFAULT_MSG ZSTD_LIBRARY ZSTD_INCLUDE_DIR )
