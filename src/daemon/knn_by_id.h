//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#pragma once

#include "sphinx.h"

enum class KnnByDocId_e
{
	RESOLVED,	///< every knn() by document id got the vector of that document
	NO_VECTOR,	///< there is no such document or it has no vector, so nothing can be found
	FAILED
};

/// knn(attr, k, docid): put the vector of that document into the queries, which all run against the same tables.
/// The document itself is excluded, unless the first query aggregates
KnnByDocId_e ResolveKnnByDocId ( VecTraits_T<CSphQuery> & dQueries, CSphString & sError );
