// Copyright (c) 2001-2026, Manticore Software LTD (https://manticoresearch.com)
#pragma once

#include <cstdint>
#include <string>
#include <vector>

using BYTE = unsigned char;

std::string Format ( const char * szFormat, ... );
int64_t MicroTimer();
std::string CurrentDirectory();
void SafeClose ( int & iFD );

template<typename F>
struct ScopeExit
{
	F m_fn;
	~ScopeExit() { m_fn(); }
};
template<typename F> ScopeExit(F) -> ScopeExit<F>;
