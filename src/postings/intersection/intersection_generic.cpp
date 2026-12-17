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

static RowID_t AdvanceFollower ( const DecodedPostingRows_t & tTerm, int & i, RowID_t tTarget )
{
	i = tTerm.AdvanceTo ( i, tTarget );
	return tTerm.m_pRows[i];
}


const Operations_t g_tGeneric { IntersectMany<AdvanceFollower> };

}
