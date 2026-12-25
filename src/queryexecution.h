//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#pragma once

class ISphQwordSetup;

// One full-text execution shares its deadline, cancellation and coroutine checkpoints across the tree.
class QueryExecution_c
{
public:
	explicit	QueryExecution_c ( const ISphQwordSetup & tSetup ) : m_tSetup(tSetup) {}

	bool		CheckContinue();
	bool		IsStopped() const { return m_bStopped; }
	void		Stop ( const char * szWarning=nullptr );

	// Only a new execution clears cancellation. Resetting a node for another segment must preserve it.
	void		Reset() { m_bStopped = false; }

private:
	const ISphQwordSetup &	m_tSetup;
	bool					m_bStopped = false;
};
