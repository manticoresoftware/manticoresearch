cmake_minimum_required ( VERSION 3.16 )
project ( manticore LANGUAGES CXX )

include ( GNUInstallDirs )
if ( DEFINED ENV{CACHEB} AND DEFINED ENV{arch} )
    set ( cache_prefix "$ENV{CACHEB}/linux-$ENV{arch}" )
    list ( APPEND CMAKE_FIND_ROOT_PATH "${cache_prefix}/nlohmann_json" "${cache_prefix}/gtest" )
endif ()
find_package ( nlohmann_json 3.7 REQUIRED )

add_library ( manticore_cli STATIC manticorecli.cpp manticoreclient.cpp
    searchdlocalclient.cpp searchdlocalhistory.cpp config.cpp support.cpp )
target_compile_features ( manticore_cli PUBLIC cxx_std_17 )
target_include_directories ( manticore_cli PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} )
target_compile_definitions ( manticore_cli PRIVATE
    MANTICORE_INSTALL_BINDIR="${CMAKE_INSTALL_FULL_BINDIR}"
    SYSCONFDIR="${CMAKE_INSTALL_FULL_SYSCONFDIR}/manticoresearch" )
if ( UNIX )
    target_compile_definitions ( manticore_cli PRIVATE HAVE_DLOPEN=1 )
endif ()
target_link_libraries ( manticore_cli PRIVATE nlohmann_json::nlohmann_json ${CMAKE_DL_LIBS} )

add_executable ( manticore manticore.cpp )
target_link_libraries ( manticore PRIVATE manticore_cli )
install ( TARGETS manticore RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} )
install ( FILES manticore.1 DESTINATION ${CMAKE_INSTALL_MANDIR}/man1 )

option ( BUILD_TESTING "Build the CLI unit tests" OFF )
if ( BUILD_TESTING )
    enable_testing ()
    find_package ( GTest CONFIG REQUIRED )
    add_executable ( manticore_tests tests/gtests_manticorecli.cpp )
    target_link_libraries ( manticore_tests PRIVATE manticore_cli GTest::gtest_main )
    add_test ( NAME manticore_tests COMMAND manticore_tests )
endif ()
