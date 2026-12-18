#
# Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
# All rights reserved
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License. You should have
# received a copy of the GPL license along with this program; if you
# did not, you can find it at http://www.gnu.org/
#

add_library ( manticore_intersection STATIC intersection_dispatch.cpp intersection_generic.cpp )
target_link_libraries ( manticore_intersection PRIVATE lextra )
target_compile_features ( manticore_intersection PRIVATE cxx_std_17 )
set_target_properties ( manticore_intersection PROPERTIES POSITION_INDEPENDENT_CODE ON UNITY_BUILD OFF )

# SSE2 is guaranteed by the x86-64 ABI. Keep other targets on the generic path.
if ( WITH_POSTINGS_SIMD AND POSTINGS_TARGET_X64 )
	target_sources ( manticore_intersection PRIVATE intersection_sse2.cpp )
	target_compile_definitions ( manticore_intersection PRIVATE INTERSECTION_HAVE_SSE2=1 )
endif ()
