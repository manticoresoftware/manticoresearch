//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include "cli_table.h"

#include "sphinxint.h"
#include "sphinxutils.h"

namespace
{

// Han, Hiragana, Katakana and Hangul characters occupy two columns of a terminal
bool IsCliWideChar ( int iCode )
{
	static const std::pair<int, int> dWideRanges[] = {
		{ 0x1100, 0x11FF }, { 0x2E80, 0x2FDF }, { 0x3005, 0x3005 }, { 0x3007, 0x3007 }, { 0x3021, 0x302F }, { 0x3038, 0x303B },
		{ 0x3041, 0x309A }, { 0x309D, 0x309F }, { 0x30A1, 0x30FA }, { 0x30FD, 0x30FF }, { 0x3131, 0x318E }, { 0x31F0, 0x321E },
		{ 0x3260, 0x327E }, { 0x32D0, 0x3357 }, { 0x3400, 0x4DBF }, { 0x4E00, 0x9FFF }, { 0xA960, 0xA97F }, { 0xAC00, 0xD7FF },
		{ 0xF900, 0xFAFF }, { 0xFF66, 0xFF6F }, { 0xFF71, 0xFF9D }, { 0xFFA0, 0xFFDC }, { 0x1B000, 0x1B16F }, { 0x20000, 0x3FFFF } };

	return std::any_of ( std::begin ( dWideRanges ), std::end ( dWideRanges ), [iCode] ( const auto & tRange ) { return iCode>=tRange.first && iCode<=tRange.second; } );
}

int CliDisplayWidth ( Str_t sLine )
{
	const BYTE * pCur = (const BYTE *)sLine.first;
	const BYTE * pEnd = pCur + sLine.second;
	int iWidth = 0;
	while ( pCur<pEnd )
		iWidth += IsCliWideChar ( sphUTF8Decode ( pCur ) ) ? 2 : 1;

	return iWidth;
}

// a multi-line value makes a multi-line table cell
CSphVector<Str_t> CliCellLines ( const CSphString & sValue )
{
	CSphVector<Str_t> dLines;
	const char * szLine = sValue.scstr();
	while ( const char * szBreak = strchr ( szLine, '\n' ) )
	{
		dLines.Add ( { szLine, int ( szBreak-szLine ) } );
		szLine = szBreak+1;
	}
	dLines.Add ( FromSz ( szLine ) );
	return dLines;
}

// floats are printed with 14 significant digits and no trailing zeros, exponents as 1.0E+25
CSphString CliFloatText ( const char * szFloat )
{
	char sBuf[32];
	snprintf ( sBuf, sizeof ( sBuf ), "%.14G", strtod ( szFloat, nullptr ) );
	const char * pExp = strchr ( sBuf, 'E' );
	if ( !pExp )
		return sBuf;

	int iMantissa = int ( pExp-sBuf );
	const char * szPoint = memchr ( sBuf, '.', iMantissa ) ? "" : ".0";
	StringBuilder_c sOut;
	sOut.Appendf ( "%.*s%sE%+d", iMantissa, sBuf, szPoint, atoi ( pExp+1 ) );
	return sOut.cstr();
}


class CliTableRowBuffer_c final : public RowBuffer_i
{
public:
	explicit CliTableRowBuffer_c ( StringBuilder_c & sOut )
		: m_sOut ( sOut )
		, m_tmStart ( sphMicroTimer() )
	{}

	void PutFloatAsString ( float fVal, const char * ) override		{ PutFloatText ( fVal ); }
	void PutDoubleAsString ( double fVal, const char * ) override	{ PutFloatText ( fVal ); }
	void PutNumAsString ( int64_t iVal ) override					{ PutNumber ( iVal ); }
	void PutNumAsString ( uint64_t uVal ) override					{ PutNumber ( uVal ); }
	void PutNumAsString ( int iVal ) override						{ PutNumber ( iVal ); }
	void PutNumAsString ( DWORD uVal ) override						{ PutNumber ( uVal ); }
	void PutFloat ( float fVal ) override							{ PutFloatText ( fVal ); }
	void PutDouble ( double fVal ) override							{ PutFloatText ( fVal ); }
	void PutInt ( int iVal ) override								{ PutNumber ( iVal ); }
	void PutInt64 ( int64_t iVal ) override							{ PutNumber ( iVal ); }
	void PutDWORD ( DWORD uVal ) override							{ PutNumber ( uVal ); }
	void PutUint64 ( uint64_t uVal ) override						{ PutNumber ( uVal ); }
	void PutMicrosec ( int64_t iUsec ) override						{ PutNumber ( iUsec ); }
	void PutArray ( const ByteBlob_t & dBlob, bool ) override		{ PutString ( B2S ( dBlob ) ); }
	void PutString ( Str_t sMsg ) override							{ m_dCells.Add ( CSphString ( sMsg ) ); }
	void PutNULL() override											{ m_dCells.Add(); }
	void Add ( BYTE ) override {}

	void HeadBegin() override
	{
		m_dColumns.Reset();
		m_dCells.Reset();
		m_iRows = 0;
	}

	void HeadColumn ( const char * szName, MysqlColumnType_e ) override
	{
		m_dColumns.Add ( szName );
	}

	bool HeadEnd ( bool, int ) override
	{
		return true;
	}

	bool Commit() override
	{
		++m_iRows;
		return true;
	}

	void Eof ( bool, int, const char * ) override
	{
		StartBlock();
		if ( !m_iRows )
		{
			PrintFooter ( "Empty set" );
			return;
		}

		PrintTable();
		CSphString sRows;
		sRows.SetSprintf ( "%d %s in set", m_iRows, m_iRows==1 ? "row" : "rows" );
		PrintFooter ( sRows.cstr() );
	}

	void Ok ( int iAffectedRows, int, const char *, bool, int64_t ) override
	{
		StartBlock();
		CSphString sRows;
		sRows.SetSprintf ( "Query OK, %d %s affected", iAffectedRows, iAffectedRows==1 ? "row" : "rows" );
		PrintFooter ( sRows.cstr() );
	}

	void Error ( const char * szError, EMYSQL_ERR eError ) override
	{
		StartBlock();
		m_sOut << "ERROR: " << szError << "\n\n";
		m_bError = true;
		m_sError = szError;
		m_eError = eError;
	}

	EMYSQL_ERR GetErrorCode() const { return m_eError; }

private:
	StringBuilder_c &	m_sOut;
	const int64_t		m_tmStart;
	StrVec_t			m_dColumns;
	StrVec_t			m_dCells;	///< values of all rows of the current result set
	int					m_iRows = 0;
	int					m_iBlocks = 0;
	EMYSQL_ERR			m_eError = EMYSQL_ERR::UNKNOWN_COM_ERROR;

	template<typename NUM>
	void PutNumber ( NUM tVal )
	{
		StringBuilder_c sVal;
		sVal << tVal;
		m_dCells.Add ( sVal.cstr() );
	}

	// takes the same text of the number as the JSON reply has
	template<typename NUM>
	void PutFloatText ( NUM tVal )
	{
		StringBuilder_c sVal;
		sVal << tVal;
		m_dCells.Add ( CliFloatText ( sVal.cstr() ) );
	}

	// every statement of the request gets its own block, separated by an empty line
	void StartBlock()
	{
		if ( m_iBlocks++ )
			m_sOut << "\n";
	}

	void PrintFooter ( const char * szRows )
	{
		m_sOut.Appendf ( "%s (%.3f sec)\n\n", szRows, (double)( sphMicroTimer()-m_tmStart )/1000000.0 );
	}

	void PrintTable()
	{
		int iColumns = m_dColumns.GetLength();
		CSphVector<int> dWidths { iColumns };
		dWidths.ZeroVec();
		auto fnWiden = [&dWidths] ( int iColumn, const CSphString & sValue )
		{
			for ( const Str_t & sLine : CliCellLines ( sValue ) )
				dWidths[iColumn] = Max ( dWidths[iColumn], CliDisplayWidth ( sLine ) );
		};

		ARRAY_FOREACH ( i, m_dColumns )
			fnWiden ( i, m_dColumns[i] );
		ARRAY_FOREACH ( i, m_dCells )
			fnWiden ( i % iColumns, m_dCells[i] );

		PrintBorder ( dWidths );
		PrintRow ( m_dColumns, dWidths );
		PrintBorder ( dWidths );
		for ( int i=0; i<m_dCells.GetLength(); i+=iColumns )
			PrintRow ( m_dCells.Slice ( i, iColumns ), dWidths );
		PrintBorder ( dWidths );
	}

	void PrintPadding ( int iCount, char cFill )
	{
		for ( int i=0; i<iCount; ++i )
			m_sOut.AppendRawChunk ( { &cFill, 1 } );
	}

	void PrintBorder ( const VecTraits_T<int> & dWidths )
	{
		m_sOut << "+";
		for ( int iWidth : dWidths )
		{
			PrintPadding ( iWidth+2, '-' );
			m_sOut << "+";
		}
		m_sOut << "\n";
	}

	void PrintRow ( const VecTraits_T<CSphString> & dValues, const VecTraits_T<int> & dWidths )
	{
		CSphVector<CSphVector<Str_t>> dCells;
		int iHeight = 1;
		for ( const auto & sValue : dValues )
		{
			dCells.Add ( CliCellLines ( sValue ) );
			iHeight = Max ( iHeight, dCells.Last().GetLength() );
		}

		for ( int iLine=0; iLine<iHeight; ++iLine )
		{
			m_sOut << "|";
			ARRAY_FOREACH ( i, dCells )
			{
				Str_t sText = iLine<dCells[i].GetLength() ? dCells[i][iLine] : dEmptyStr;
				m_sOut << " ";
				m_sOut.AppendRawChunk ( sText );
				PrintPadding ( dWidths[i]-CliDisplayWidth ( sText ), ' ' );
				m_sOut << " |";
			}
			m_sOut << "\n";
		}
	}
};


/// drops "-- text" and "# text" up to the end of the line. Clients of /cli may send them, the parser takes only /* */
CSphString StripLineComments ( Str_t sQuery )
{
	StringBuilder_c sRes;
	const char * pKept = sQuery.first;
	const char * pEnd = sQuery.first+sQuery.second;
	char cQuote = 0;
	bool bBlock = false;
	for ( const char * p = sQuery.first; p<pEnd; ++p )
	{
		const char cNext = p+1<pEnd ? p[1] : '\0';
		if ( cQuote )
		{
			if ( *p=='\\' )
				++p;
			else if ( *p==cQuote )
				cQuote = 0;
		} else if ( bBlock )
		{
			if ( *p=='*' && cNext=='/' )
			{
				bBlock = false;
				++p;
			}
		} else if ( *p=='\'' || *p=='"' || *p=='`' )
			cQuote = *p;
		else if ( *p=='/' && cNext=='*' )
		{
			bBlock = true;
			++p;
		} else if ( *p=='#' || ( *p=='-' && cNext=='-' && ( p+2==pEnd || sphIsSpace ( p[2] ) ) ) )
		{
			sRes.AppendRawChunk ( { pKept, int ( p-pKept ) } );
			while ( p+1<pEnd && p[1]!='\n' )
				++p;
			pKept = p+1;
		}
	}
	if ( pKept<pEnd )
		sRes.AppendRawChunk ( { pKept, int ( pEnd-pKept ) } );
	return sRes.cstr();
}

} // namespace


bool ExecuteCliTable ( Str_t sQuery, StringBuilder_c & sReply, CSphString & sError, EMYSQL_ERR & eError )
{
	CliTableRowBuffer_c tOut ( sReply );
	const CSphString sStripped = StripLineComments ( sQuery );
	session::Execute ( FromStr ( sStripped ), tOut );
	if ( !tOut.IsError() )
		return true;

	sError = tOut.GetError();
	eError = tOut.GetErrorCode();
	return false;
}
