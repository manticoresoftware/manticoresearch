# only cmake since 3.17 supports packaging of debuginfo
cmake_minimum_required ( VERSION 3.17 )

set ( CMAKE_INSTALL_FULL_RUNSTATEDIR "/run")
set ( CMAKE_INSTALL_RUNSTATEDIR "run")

if (NOT installed)
	# start with short route - set all paths
	set ( CPACK_PACKAGING_INSTALL_PREFIX "/" )
	set ( CMAKE_INSTALL_PREFIX "${CPACK_PACKAGING_INSTALL_PREFIX}" CACHE PATH "prefix from distr build" FORCE )
	include ( GNUInstallDirs )
	SET ( FULL_SHARE_DIR "${CMAKE_INSTALL_FULL_DATADIR}/manticore" )
	SET ( LOCALDATADIR "${CMAKE_INSTALL_FULL_LOCALSTATEDIR}/lib/manticore" ) # will be used also in the app
	SET ( CMAKE_INSTALL_FULL_LOCALLIBDIR "${CMAKE_INSTALL_PREFIX}usr/local/lib" )
	set ( installed ON )
	diag ( CPACK_PACKAGING_INSTALL_PREFIX CMAKE_INSTALL_PREFIX )
endif ()

if (only_set_paths)
	return ()
endif ()

# Ensure source directory path is long enough for debuginfo packaging
# When version numbers increase (e.g., 13.15.9 -> 13.15.10), the debuginfo path
# can become longer than the source dir path, causing CPack RPM to fail.
# Create a symlink to make the source path longer if needed.
set ( LONG_SOURCE_PATH "/builds_manticoresearch_dev_usr_src_debug_manticore_component_src_0_0" )
if (NOT EXISTS "${LONG_SOURCE_PATH}")
	message ( STATUS "Creating symlink ${LONG_SOURCE_PATH} -> ${CMAKE_SOURCE_DIR} for RPM debuginfo packaging" )
	execute_process (
		COMMAND ${CMAKE_COMMAND} -E create_symlink "${CMAKE_SOURCE_DIR}" "${LONG_SOURCE_PATH}"
		RESULT_VARIABLE SYMLINK_RESULT
		ERROR_QUIET
		OUTPUT_QUIET
	)
	if (SYMLINK_RESULT EQUAL 0)
		message ( STATUS "Symlink created successfully" )
	else ()
		message ( WARNING "Failed to create symlink ${LONG_SOURCE_PATH}. You may need to create it manually with: ln -s $(pwd) ${LONG_SOURCE_PATH}" )
	endif ()
else ()
	# Check if existing path is a symlink pointing to our source dir
	get_filename_component ( ACTUAL_SOURCE_DIR "${CMAKE_SOURCE_DIR}" REALPATH )
	get_filename_component ( SYMLINK_TARGET "${LONG_SOURCE_PATH}" REALPATH )
	if (NOT ACTUAL_SOURCE_DIR STREQUAL SYMLINK_TARGET)
		message ( STATUS "Symlink ${LONG_SOURCE_PATH} exists but points elsewhere" )
	endif ()
endif ()

# Common rpm-specific build variables
set ( CPACK_GENERATOR RPM )

# Parse version dependencies from file and assign it to vars
include( builds/VersionDeps )
set ( DEP_TZDATA_VERSION "${TZDATA_VERNUM}_${TZDATA_VERDATE}.${TZDATA_VERHASH}" )
set ( DEP_BACKUP_VERSION "${BACKUP_VERNUM}_${BACKUP_VERDATE}.${BACKUP_VERHASH}" )

set ( CPACK_COMPONENTS_GROUPING IGNORE )
set ( CPACK_RPM_FILE_NAME RPM-DEFAULT )
if (RELEASE_DIST)
	set ( CPACK_RPM_PACKAGE_RELEASE 1${RELEASE_DIST} )
	set ( MYVER "${CPACK_RPM_PACKAGE_VERSION}-${CPACK_RPM_PACKAGE_RELEASE}" )
else ()
	set ( CPACK_RPM_PACKAGE_RELEASE 1 )
	set ( CPACK_RPM_PACKAGE_RELEASE_DIST ON )
	set ( MYVER "${CPACK_RPM_PACKAGE_VERSION}-${CPACK_RPM_PACKAGE_RELEASE}%{?dist}" )
endif ()
set ( CPACK_RPM_PACKAGE_GROUP "Applications/Internet" )
set ( CPACK_RPM_PACKAGE_ARCHITECTURE ${CMAKE_SYSTEM_PROCESSOR} )

set ( CPACK_RPM_SEARCHD_PACKAGE_NAME "manticore-server-core" )
# searchd loads curl and librdkafka at run time, so rpmbuild does not see them; librdkafka serves only Kafka sources,
# and Suggests is the only weak dependency which CPack of the CMake that builds the packages can write
set ( CPACK_RPM_SEARCHD_PACKAGE_REQUIRES "manticore-common = ${MYVER}, manticore-tzdata => ${DEP_TZDATA_VERSION}, manticore-tzdata < ${TZDATA_VERNUM_MAX}, libcurl >= 7.29.0" )
set ( CPACK_RPM_SEARCHD_PACKAGE_SUGGESTS "librdkafka" )
set ( CPACK_RPM_SEARCHD_INSTALL_WITH_EXEC ON )
set ( CPACK_RPM_SEARCHD_PACKAGE_OBSOLETES "sphinx" )

set ( CPACK_RPM_SERVER_PACKAGE_NAME "manticore-server" )
set ( CPACK_RPM_SERVER_PACKAGE_REQUIRES "manticore-server-core = ${MYVER}" )
set ( CPACK_RPM_SERVER_PACKAGE_DEBUG OFF )

set ( CPACK_RPM_TOOLS_PACKAGE_NAME "manticore-tools" )
set ( CPACK_RPM_TOOLS_PACKAGE_REQUIRES "manticore-common = ${MYVER}" )
set ( CPACK_RPM_TOOLS_PACKAGE_REQUIRES "manticore-backup >= ${DEP_BACKUP_VERSION}, manticore-backup < ${BACKUP_VERNUM_MAX}" )
set ( CPACK_RPM_TOOLS_PACKAGE_OBSOLETES "sphinx" )

set ( CPACK_RPM_DEVEL_PACKAGE_NAME "manticore-devel" )
set ( CPACK_RPM_DEVEL_PACKAGE_ARCHITECTURE noarch )

set ( CPACK_RPM_ICUDATA_PACKAGE_NAME "manticore-icudata" )
set ( CPACK_RPM_ICUDATA_FILE_NAME "manticore-icudata-65l.rpm" )
set ( CPACK_RPM_ICUDATA_PACKAGE_ARCHITECTURE noarch )

set ( CPACK_RPM_COMMON_PACKAGE_NAME "manticore-common" )
set ( CPACK_RPM_COMMON_PACKAGE_ARCHITECTURE noarch )
set ( CPACK_RPM_COMMON_PACKAGE_CONFLICTS "sphinx" )

set ( CPACK_RPM_META_PACKAGE_NAME "manticore" )
set ( CPACK_RPM_META_PACKAGE_REQUIRES "manticore-server = ${MYVER}, manticore-tools = ${MYVER}, manticore-devel = ${MYVER}, manticore-icudata" )
set ( CPACK_RPM_META_PACKAGE_CONFLICTS "sphinx" )
# manticore-buddy was a helper package whose features are now in searchd: the upgrade removes it
set ( CPACK_RPM_META_PACKAGE_OBSOLETES "manticore-all, manticore-buddy" )
set ( CPACK_RPM_META_BUILD_SOURCE_DIRS_PREFIX OFF )

set ( CPACK_RPM_CONVERTER_PACKAGE_NAME "manticore-converter" )
set ( CPACK_RPM_CONVERTER_FILE_NAME "RPM-DEFAULT" )

# other vars defined in CommonInfo
set ( CPACK_RPM_SEARCHD_DEBUGINFO_PACKAGE ON )
set ( CPACK_RPM_SERVER_DEBUGINFO_PACKAGE OFF )
set ( CPACK_RPM_TOOLS_DEBUGINFO_PACKAGE ON )
set ( CPACK_RPM_DEVEL_DEBUGINFO_PACKAGE OFF )
set ( CPACK_RPM_ICUDATA_DEBUGINFO_PACKAGE OFF )
set ( CPACK_RPM_META_DEBUGINFO_PACKAGE OFF )
set ( CPACK_RPM_CONVERTER_DEBUGINFO_PACKAGE ON )

set ( CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION "/;/tmp;/usr/share/man;/var;/var/lib;/run" )
list ( APPEND CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION "/usr/share/man/man1;/var/log" )
list ( APPEND CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION "/usr/lib/systemd;/usr/lib/systemd/system-generators;/usr/lib/tmpfiles.d" )

#set ( CPACK_BUILD_SOURCE_DIRS OFF )
#string ( LENGTH "${CMAKE_SOURCE_DIR}" source_dir_len_ )
#if (source_dir_len_ LESS 75)
#	message ( STATUS "set src prefix to /tmp/m due to too long path" )
#	set ( CPACK_RPM_BUILD_SOURCE_DIRS_PREFIX "/tmp" )
#endif ()

# SRPM (Source RPM) configuration
# Note: CPack's RPM generator cannot generate SRPMs with component-based packaging
# When SRPM generation is requested, we provide instructions for manual SRPM creation
if (CPACK_RPM_PACKAGE_SOURCES)
	message ( WARNING "SRPM generation with component-based packaging is not supported by CPack." )
	message ( STATUS "To build SRPMs, use the separate source configuration:" )
	message ( STATUS "  cpack -G RPM --config ./CPackSourceConfig.cmake" )
	message ( STATUS "The CPackSourceConfig.cmake file is generated during cmake configuration." )
	message ( STATUS "Disabling CPACK_RPM_PACKAGE_SOURCES to allow binary RPM generation." )
	unset ( CPACK_RPM_PACKAGE_SOURCES )
endif ()

#set ( CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST "/usr/include" )
set ( CPACK_RPM_COMMON_USER_FILELIST
		"%config(noreplace) %{_sysconfdir}/manticoresearch/manticore.conf"
		)
set ( CPACK_RPM_SEARCHD_USER_FILELIST
		"%config(noreplace) %{_sysconfdir}/logrotate.d/manticore"
		)
if ( PACK_BUNDLE AND NOT WIN32 )
	# Bundle config files must keep the same noreplace semantics as the split RPMs.
	set ( CPACK_RPM_BUNDLE_USER_FILELIST
			"%config(noreplace) %{_sysconfdir}/manticoresearch/manticore.conf"
			"%config(noreplace) %{_sysconfdir}/logrotate.d/manticore"
			)
endif ()

set ( CPACK_RPM_SPEC_MORE_DEFINE
		"%define _scripts ${MANTICORE_BINARY_DIR}
%define manticore_user manticore
%define manticore_group manticore" )

SET ( CPACK_RPM_PACKAGE_LICENSE "GNU General Public License v. 3 (GPL3)" )

set ( SCR "${CMAKE_CURRENT_SOURCE_DIR}/dist/rpm" ) # a shortcut
set ( dirserver "${MANTICORE_BINARY_DIR}/config/server" )
set ( dircommon "${MANTICORE_BINARY_DIR}/config/common" )
set ( dircore "${MANTICORE_BINARY_DIR}/config/core" )
set ( dirtools "${MANTICORE_BINARY_DIR}/config/tools" )
# Bundle script fragments are generated next to the split-package script files.
set ( dirbundle "${MANTICORE_BINARY_DIR}/config/bundle" )

# server (service)
set ( CPACK_RPM_SERVER_BUILDREQUIRES "systemd-units" )
set ( CPACK_RPM_SERVER_POST_INSTALL_SCRIPT_FILE "${dirserver}/manticore.post" )

if ( PACK_BUNDLE AND NOT WIN32 )
	# Bundle install/uninstall hooks reuse the same behavior as the split RPMs.
	set ( CPACK_RPM_BUNDLE_POST_INSTALL_SCRIPT_FILE "${dirbundle}/manticore.post" )
	set ( CPACK_RPM_BUNDLE_PRE_UNINSTALL_SCRIPT_FILE "${SCR}/manticore-tools.preun" )
endif ()

# server (core)
set ( CPACK_RPM_SEARCHD_POST_INSTALL_SCRIPT_FILE "${dircore}/manticore.post" )

# common
set ( CPACK_RPM_COMMON_POST_INSTALL_SCRIPT_FILE "${dircommon}/manticore.post" )

# tools
set ( CPACK_RPM_TOOLS_BUILDREQUIRES "systemd-units" )
set ( CPACK_RPM_TOOLS_PRE_UNINSTALL_SCRIPT_FILE "${SCR}/manticore-tools.preun" )

# now get system paths. These variables are used in configure substitutions below
set ( CMAKE_INSTALL_LIB "lib" )
GNUInstallDirs_get_absolute_install_dir ( CMAKE_INSTALL_FULL_LIB CMAKE_INSTALL_LIB LIBDIR )

# block below used to patch the minconf - add a slash at the end of 'binlog_path' section
configure_config ( lib/manticore )

configure_file ( ${SCR}/manticore.logrotate.in "${MANTICORE_BINARY_DIR}/manticore.logrotate" @ONLY )
configure_file ( ${SCR}/manticore-common.post.in "${dircommon}/manticore.post" @ONLY )
configure_file ( ${SCR}/manticore-core.post.in "${dircore}/manticore.post" @ONLY )
configure_file ( ${SCR}/manticore-server.post.in "${dirserver}/manticore.post" @ONLY )
if ( PACK_BUNDLE AND NOT WIN32 )
	file ( MAKE_DIRECTORY "${dirbundle}" )
	# Concatenate the split RPM post-install scripts so bundle setup stays in sync.
	file ( READ "${dircommon}/manticore.post" _BUNDLE_POST_COMMON )
	file ( READ "${dircore}/manticore.post" _BUNDLE_POST_CORE )
	file ( READ "${dirserver}/manticore.post" _BUNDLE_POST_SERVER )
	file ( WRITE "${dirbundle}/manticore.post" "${_BUNDLE_POST_COMMON}\n${_BUNDLE_POST_CORE}\n${_BUNDLE_POST_SERVER}\n" )
endif ()
configure_file ( ${SCR}/manticore.tmpfiles.in "${MANTICORE_BINARY_DIR}/manticore.tmpfiles" @ONLY )
configure_file ( ${SCR}/manticore.service.in "${dirserver}/manticore.service" @ONLY )
configure_file ( ${SCR}/manticore-indexer.service.in "${dirtools}/manticore-indexer.service" @ONLY )
configure_file ( ${SCR}/manticore-indexer@.service.in "${dirtools}/manticore-indexer@.service" @ONLY )
configure_file ( ${SCR}/manticore-indexer_global.default.in "${dirtools}/manticore-indexer_global" @ONLY )

# installation

# stuff going to /etc
# CMAKE_INSTALL_SYSCONFDIR					etc 					/etc
install ( FILES ${MANTICORE_BINARY_DIR}/manticore.conf DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/manticoresearch COMPONENT common )
install ( FILES ${MANTICORE_BINARY_DIR}/manticore.logrotate DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/logrotate.d COMPONENT searchd RENAME manticore )
install ( FILES ${dirtools}/manticore-indexer_global DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/default COMPONENT tools )


# stuff going to /var
# CMAKE_INSTALL_LOCALSTATEDIR				var 					/var
install ( DIRECTORY DESTINATION ${CMAKE_INSTALL_LOCALSTATEDIR}/lib/manticore COMPONENT common )
install ( DIRECTORY DESTINATION ${CMAKE_INSTALL_LOCALSTATEDIR}/log/manticore COMPONENT searchd )

# stuff that should go to /lib -> actually to /usr/lib
# CMAKE_INSTALL_LIBDIR						usr/lib64 				/usr/lib64
## note! file below is NOT manticore config, that is config of tmpfiles!
install ( FILES ${MANTICORE_BINARY_DIR}/manticore.tmpfiles DESTINATION ${CMAKE_INSTALL_LIB}/tmpfiles.d COMPONENT server RENAME searchd.conf )

# stuff that should go to /lib -> actually to /usr/lib
install ( FILES "${dirserver}/manticore.service" DESTINATION ${CMAKE_INSTALL_LIBDIR}/systemd/system COMPONENT server )
install ( FILES "${dirtools}/manticore-indexer.service" DESTINATION ${CMAKE_INSTALL_LIBDIR}/systemd/system COMPONENT tools )
install ( FILES "${dirtools}/manticore-indexer@.service" DESTINATION ${CMAKE_INSTALL_LIBDIR}/systemd/system COMPONENT tools )

# binaries go to /usr/bin (here is only new cluster, rest is in main file, installing targets)
# CMAKE_INSTALL_BINDIR						usr/bin 				/usr/bin
install ( PROGRAMS "dist/rpm/manticore_new_cluster" DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT server )


#fixup - CMAKE_INSTALL_DOCDIR is share/doc/MANTICORE, fixup to share/doc/manticore
set ( CMAKE_INSTALL_DOCDIR "${CMAKE_INSTALL_DATAROOTDIR}/doc/manticore" )
GNUInstallDirs_get_absolute_install_dir ( CMAKE_INSTALL_FULL_DOCDIR CMAKE_INSTALL_DOCDIR DOCDIR )

# stuff going to /usr/share/man, /usr/share/doc
# CMAKE_INSTALL_MANDIR						usr/share/man 			/usr/share/man
# CMAKE_INSTALL_DOCDIR						usr/share/doc/manticore /usr/share/doc/manticore
install ( FILES doc/indexer.1 doc/indextool.1 DESTINATION ${CMAKE_INSTALL_MANDIR}/man1 COMPONENT tools )
install ( FILES doc/searchd.1 DESTINATION ${CMAKE_INSTALL_MANDIR}/man1 COMPONENT searchd )
install ( FILES ${MANTICORE_BINARY_DIR}/manticore.conf DESTINATION ${CMAKE_INSTALL_DOCDIR} COMPONENT common RENAME manticore.conf.dist )
install ( FILES LICENSE INSTALL DESTINATION ${CMAKE_INSTALL_DOCDIR} COMPONENT common )
install ( FILES example.sql DESTINATION ${CMAKE_INSTALL_DOCDIR} COMPONENT tools )

# stuff going to /usr/share/manticore
# CMAKE_INSTALL_DATAROOTDIR					usr/share 				/usr/share
# CMAKE_INSTALL_DATADIR						usr/share 				/usr/share
install ( DIRECTORY misc/stopwords DESTINATION ${CMAKE_INSTALL_DATADIR}/manticore COMPONENT common )

# stuff going to /usr/local/
install ( DIRECTORY DESTINATION /usr/local/lib/manticore COMPONENT common )

# Install sysctl configuration for Manticore Search
install ( FILES dist/70-manticore.conf DESTINATION /etc/sysctl.d COMPONENT common )


if (WITH_ICU AND WITH_ICU_FORCE_STATIC)
	install_icudata ( ${FULL_SHARE_DIR}/icu )
endif ()

if (NOT NOAPI)
	install ( DIRECTORY api DESTINATION ${CMAKE_INSTALL_DATADIR}/manticore COMPONENT searchd )
endif ()

if ( PACK_BUNDLE AND NOT WIN32 )
	# Install the merged bundle payload in addition to the normal split RPMs.
	set ( CPACK_RPM_BUNDLE_POST_INSTALL_SCRIPT_FILE "${dirbundle}/manticore.post" )
	set ( CPACK_RPM_BUNDLE_PRE_UNINSTALL_SCRIPT_FILE "${SCR}/manticore-tools.preun" )
	_manticore_bundle_base_install_rules ()
	# Bundle: server/tools extras this distro creates (RPM does not create etc/default/manticore).
	_manticore_bundle_server_tools_install_rules ()
endif ()

get_cmake_property ( CPACK_COMPONENTS_ALL COMPONENTS )
if (NOT PACK_BUNDLE)
	# In bundle mode, the bundle component replaces the old meta package entry.
	list ( APPEND CPACK_COMPONENTS_ALL "meta" )
endif ()

# uncomment this line to produce long (really long) verbose output of rpm building
#set ( CPACK_RPM_PACKAGE_DEBUG ON )
