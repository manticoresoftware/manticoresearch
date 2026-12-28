//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "knn_by_id.h"

#include "queuecreator.h"
#include "sphinxfilter.h"
#include "table_rows.h"

// dVec stays empty if there is no document or no vector in it
static bool FetchDocVector ( const CSphString & sIndexes, const KnnSearchSettings_t & tKNN, CSphVector<float> & dVec, CSphString & sError )
{
	CSphQuery tQuery = AllRowsQuery ( sIndexes, 1 );
	tQuery.m_sSelect = tKNN.m_sAttr;
	tQuery.m_dItems[0].m_sExpr = tKNN.m_sAttr;
	tQuery.m_dItems[0].m_sAlias = tKNN.m_sAttr;
	tQuery.m_dFilters.Add ( MakeDocIdFilter ( *tKNN.m_tDocId, false ) );
	return RunUnloggedQuery ( tQuery, [&] ( const AggrResult_t & tRes )
	{
		if ( tRes.IsEmpty() )
		{
			// a part of the table which did not answer may have the document
			sError = tRes.m_sWarning;
			return sError.IsEmpty();
		}

		const CSphColumnInfo * pAttr = tRes.m_tSchema.GetAttr ( tKNN.m_sAttr.cstr() );
		if ( !pAttr )
		{
			sError.SetSprintf ( "requested KNN search attribute '%s' not found", tKNN.m_sAttr.cstr() );
			return false;
		}

		const SphAttr_t tValue = tRes.m_dResults.First().m_dMatches.First().GetAttr ( pAttr->m_tLocator );

		// an unset attribute of any type counts as "no vector"
		if ( !tValue )
			return true;

		if ( pAttr->m_eAttrType!=SPH_ATTR_FLOAT_VECTOR && pAttr->m_eAttrType!=SPH_ATTR_FLOAT_VECTOR_PTR )
		{
			sError.SetSprintf ( "KNN search attribute '%s' is not a float vector", tKNN.m_sAttr.cstr() );
			return false;
		}

		ByteBlob_t tBlob = sphUnpackPtrAttr ( (const BYTE *)tValue );
		dVec.Resize ( tBlob.second / sizeof(float) );
		memcpy ( dVec.Begin(), tBlob.first, dVec.GetLengthBytes() );
		return true;
	}, sError );
}

KnnByDocId_e ResolveKnnByDocId ( VecTraits_T<CSphQuery> & dQueries, CSphString & sError )
{
	// count() and GROUP BY include the source document; rows, facets and aggregations of rows do not
	// facets merge their columns into the select list of the head, whose own list is then in m_dRefItems
	CSphQuery tHead = dQueries[0];
	if ( !tHead.m_dRefItems.IsEmpty() )
		tHead.m_dItems.SwapData ( tHead.m_dRefItems );

	const bool bExclude = tHead.m_sGroupBy.IsEmpty() && !HasImplicitGrouping ( tHead );

	// facets and aggregations repeat the knn() of the first query, so the document is read once
	const KnnSearchSettings_t * pFetched = nullptr;
	DocID_t tFetched = 0;

	for ( CSphQuery & tQuery : dQueries )
		for ( KnnSearchSettings_t & tKNN : tQuery.m_dKnnSettings )
		{
			if ( !tKNN.m_tDocId )
				continue;

			if ( pFetched && tFetched==*tKNN.m_tDocId && pFetched->m_sAttr==tKNN.m_sAttr )
				tKNN.m_dVec = pFetched->m_dVec;
			else if ( !FetchDocVector ( tQuery.m_sIndexes, tKNN, tKNN.m_dVec, sError ) )
				return KnnByDocId_e::FAILED;

			if ( tKNN.m_dVec.IsEmpty() )
				return KnnByDocId_e::NO_VECTOR;

			pFetched = &tKNN;
			tFetched = *tKNN.m_tDocId;
			if ( bExclude )
				AddQueryFilter ( tQuery, MakeDocIdFilter ( tFetched, true ) );

			tKNN.m_tDocId.reset();
		}

	return KnnByDocId_e::RESOLVED;
}
