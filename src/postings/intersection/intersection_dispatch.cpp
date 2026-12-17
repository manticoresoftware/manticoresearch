//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "intersection_impl.h"

namespace intersection
{

const Operations_t & GetOperations()
{
#ifdef INTERSECTION_HAVE_SSE2
	return g_tSse2;
#else
	return g_tGeneric;
#endif
}


const Operations_t * GetOperations ( postings::Backend_e eBackend )
{
	switch ( eBackend )
	{
	case postings::Backend_e::AUTO:		return &GetOperations();
	case postings::Backend_e::SCALAR:	return &g_tGeneric;
	case postings::Backend_e::SIMD:
#ifdef INTERSECTION_HAVE_SSE2
		return &g_tSse2;
#else
		return nullptr;
#endif
	}

	return nullptr;
}

}
