//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#pragma once

#include "sphinxstd.h"

/// what a statement that holds a table name does with it
enum class NameUse_e
{
	CREATE,
	IMPORT
};

/// A statement that creates tables holds their names until it ends. So long work needs no lock, and only
/// statements about the same name are affected
class TableNameReservation_c : public ISphNoncopyable
{
public:
	~TableNameReservation_c();

	/// Takes the names, all or none, in addition to those already taken. Waits while another statement creates one of
	/// them. False, with the error of the statement, when a name is held by an IMPORT
	bool Reserve ( const StrVec_t & dNames, NameUse_e eUse, CSphString & sError );
	bool Reserve ( const CSphString & sName, NameUse_e eUse, CSphString & sError );

private:
	StrVec_t m_dNames;
};
