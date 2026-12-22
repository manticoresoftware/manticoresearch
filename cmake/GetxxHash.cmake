cmake_minimum_required ( VERSION 3.17 FATAL_ERROR )

set ( XXH_REPO "https://github.com/manticoresoftware/xxHash" )
set ( XXH_REV "72997b0" )
set ( XXH_SRC_MD5 "90a5d68bf9d3adbb6d6155bbf12805de" )

set ( XXH_GITHUB "${XXH_REPO}/archive/${XXH_REV}.zip" )
set ( XXH_BUNDLE "${LIBS_BUNDLE}/xxHash-${XXH_REV}.zip" )

include ( update_bundle )

# src/std/hash.h uses XXH_INLINE_ALL, so only the pinned header is needed.
select_nearest_url ( XXH_PLACE xxhash ${XXH_BUNDLE} ${XXH_GITHUB} )
fetch_and_check ( xxhash ${XXH_PLACE} ${XXH_SRC_MD5} XXH_SRC )

add_library ( xxHash::xxhash INTERFACE IMPORTED )
target_include_directories ( xxHash::xxhash INTERFACE "${XXH_SRC}" )
