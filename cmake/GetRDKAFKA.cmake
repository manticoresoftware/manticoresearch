cmake_minimum_required ( VERSION 3.19 FATAL_ERROR )

set ( RDKAFKA_VERSION "2.16.0" )
set ( RDKAFKA_GITHUB "https://github.com/confluentinc/librdkafka/archive/refs/tags/v${RDKAFKA_VERSION}.tar.gz" )
set ( RDKAFKA_BUNDLE "${LIBS_BUNDLE}/librdkafka-v${RDKAFKA_VERSION}.tar.gz" )
set ( RDKAFKA_SRC_MD5 "6d2c62921241863d2bc95c58be27af6f" )

set ( RDKAFKA_ZSTD_GITHUB "https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz" )
set ( RDKAFKA_ZSTD_BUNDLE "${LIBS_BUNDLE}/zstd-1.5.7.tar.gz" )
set ( RDKAFKA_ZSTD_SRC_MD5 "780fc1896922b1bc52a4e90980cdda48" )

# The library is a module of the daemon, as Galera is: it is loaded when the first Kafka source needs it. It can not be linked
# statically, as it has its own versions of LZ4 and cJSON, which the daemon has too.
if (WIN32)
	set ( LIB_MANTICORE_RDKAFKA "lib_manticore_rdkafka.dll" )
else ()
	set ( LIB_MANTICORE_RDKAFKA "lib_manticore_rdkafka.so" )
endif ()

include ( update_bundle )
get_build ( RDKAFKA_BUILD "rdkafka-${RDKAFKA_VERSION}" )

# not find_package, as the config of librdkafka looks for the libraries which it was built with, and nobody links it here
macro ( return_if_rdkafka_built LEGEND )
	if (EXISTS "${RDKAFKA_BUILD}/${LIB_MANTICORE_RDKAFKA}")
		add_library ( RdKafka::rdkafka MODULE IMPORTED )
		set_target_properties ( RdKafka::rdkafka PROPERTIES
				IMPORTED_LOCATION "${RDKAFKA_BUILD}/${LIB_MANTICORE_RDKAFKA}"
				INTERFACE_INCLUDE_DIRECTORIES "${RDKAFKA_BUILD}/include" )
	endif ()
	return_if_target_found ( RdKafka::rdkafka "${LEGEND}" )
endmacro ()

return_if_rdkafka_built ( "found ready (no need to build)" )

# not found. Populate and prepare sources
select_nearest_url ( RDKAFKA_PLACE rdkafka ${RDKAFKA_BUNDLE} ${RDKAFKA_GITHUB} )
fetch_and_check ( rdkafka ${RDKAFKA_PLACE} ${RDKAFKA_SRC_MD5} RDKAFKA_SRC )
select_nearest_url ( RDKAFKA_ZSTD_PLACE rdkafka_zstd ${RDKAFKA_ZSTD_BUNDLE} ${RDKAFKA_ZSTD_GITHUB} )
fetch_and_check ( rdkafka_zstd ${RDKAFKA_ZSTD_PLACE} ${RDKAFKA_ZSTD_SRC_MD5} RDKAFKA_ZSTD_SRC )

# messages may be compressed with gzip, so take the zlib which is found for the daemon
if (TARGET ZLIB::ZLIB)
	get_target_property ( _path ZLIB::ZLIB IMPORTED_IMPLIB )
	if (NOT _path)
		get_target_property ( _path ZLIB::ZLIB LOCATION )
	endif ()
	get_target_property ( _include ZLIB::ZLIB INTERFACE_INCLUDE_DIRECTORIES )
	set ( RDKAFKA_ZLIB -DWITH_ZLIB=1 -DZLIB_LIBRARY_RELEASE=${_path} -DZLIB_INCLUDE_DIR=${_include} )
else ()
	set ( RDKAFKA_ZLIB -DWITH_ZLIB=0 )
endif ()

configure_file ( ${MANTICORE_SOURCE_DIR}/cmake/rdkafka-imported.cmake.in rdkafka-build/CMakeLists.txt @ONLY ) # consumes RDKAFKA_SRC, RDKAFKA_ZSTD_SRC, RDKAFKA_ZLIB, RDKAFKA_BUILD, LIB_MANTICORE_RDKAFKA
execute_process ( COMMAND ${CMAKE_COMMAND} -G "${CMAKE_GENERATOR}" . WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/rdkafka-build )
execute_process ( COMMAND ${CMAKE_COMMAND} --build . WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/rdkafka-build )

return_if_rdkafka_built ( "was built and saved" )
message ( FATAL_ERROR "librdkafka was not built" )
