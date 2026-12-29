# The build of librdkafka includes this file, see rdkafka-imported.cmake.in

install ( PROGRAMS $<TARGET_FILE:rdkafka> DESTINATION . RENAME ${LIB_MANTICORE_RDKAFKA} COMPONENT module )
install ( FILES src/rdkafka.h DESTINATION include/librdkafka COMPONENT module )

# without a soname, as a package with our library would otherwise claim to provide librdkafka.so.1 of the system
cmake_language ( DEFER CALL set_target_properties rdkafka PROPERTIES NO_SONAME ON )

# messages may be compressed with zstd. It is compiled in, as not every system which we build for has it with all its headers
file ( GLOB RDKAFKA_ZSTD_SOURCES "${RDKAFKA_ZSTD_SRC}/lib/common/*.c" "${RDKAFKA_ZSTD_SRC}/lib/compress/*.c" "${RDKAFKA_ZSTD_SRC}/lib/decompress/*.c" )
add_library ( rdkafka_zstd STATIC ${RDKAFKA_ZSTD_SOURCES} )
set_target_properties ( rdkafka_zstd PROPERTIES POSITION_INDEPENDENT_CODE ON )
target_compile_definitions ( rdkafka_zstd PRIVATE ZSTD_DISABLE_ASM=1 )
# what find_package ( ZSTD ) of librdkafka looks for
set ( ZSTD_LIBRARY_RELEASE rdkafka_zstd )
set ( ZSTD_INCLUDE_DIR "${RDKAFKA_ZSTD_SRC}/lib" )

# the headers of FreeBSD hide gettimeofday() and alloca() after librdkafka has asked for plain POSIX
if (CMAKE_SYSTEM_NAME STREQUAL FreeBSD)
	add_compile_definitions ( __XSI_VISIBLE=700 __BSD_VISIBLE=1 )
endif ()

# searchd exports its LZ4 and cJSON, and the loader would use them in place of the versions which librdkafka has inside
if (UNIX AND NOT APPLE)
	add_link_options ( LINKER:-Bsymbolic )
endif ()
