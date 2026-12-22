/*
 *  spcflags.hpp - CPU special flags
 *
 *  Kheperix (C) 2003-2005 Gwenole Beauchesne
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#ifndef SPCFLAGS_H
#define SPCFLAGS_H

/**
 *		Basic special flags
 **/

enum {
	SPCFLAG_CPU_EXEC_RETURN			= 1 << 0,	// Return from emulation loop
	SPCFLAG_CPU_TRIGGER_INTERRUPT	= 1 << 1,	// Trigger user interrupt
	SPCFLAG_CPU_HANDLE_INTERRUPT	= 1 << 2,	// Call user interrupt handler
	SPCFLAG_CPU_ENTER_MON			= 1 << 3,	// Enter cxmon
	SPCFLAG_JIT_EXEC_RETURN			= 1 << 4,	// Return from compiled code
};

class basic_spcflags
{
	uint32 mask;

public:

	basic_spcflags()
		{ init(); }

	void init()
		{ init(0); }

	bool empty() const
		{ return (get() == 0); }

	bool test(uint32 v) const
		{ return (get() & v) != 0; }

	void init(uint32 v)
	{
#ifdef _MSC_VER
		InterlockedExchange((volatile LONG *)&mask, (LONG)v);
#else
		__atomic_store_n(&mask, v, __ATOMIC_SEQ_CST);
#endif
	}

	uint32 get() const
	{
#ifdef _MSC_VER
		return (uint32)InterlockedCompareExchange((volatile LONG *)&mask, 0, 0);
#else
		return __atomic_load_n(&mask, __ATOMIC_ACQUIRE);
#endif
	}

	void set(uint32 v)
	{
#ifdef _MSC_VER
		InterlockedOr((volatile LONG *)&mask, (LONG)v);
#else
		__atomic_fetch_or(&mask, v, __ATOMIC_SEQ_CST);
#endif
	}

	void clear(uint32 v)
	{
#ifdef _MSC_VER
		InterlockedAnd((volatile LONG *)&mask, (LONG)~v);
#else
		__atomic_fetch_and(&mask, ~v, __ATOMIC_SEQ_CST);
#endif
	}
};

#endif /* SPCFLAGS_H */
