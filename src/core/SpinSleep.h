// Hybrid spin-sleep wait, as the spin_sleep Rust crate: the timer sleeps to within its learned overshoot
// of the deadline, the rest is spun. Spins only when the wait is shorter than the timer can be trusted for.
#pragma once

#include <windows.h>
#include <algorithm>

#include "core/Util.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

class SpinSleeper
{
public:
    SpinSleeper()
    {
        m_hTimer = CreateWaitableTimerExW( nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS );
        if ( !m_hTimer ) m_hTimer = CreateWaitableTimerExW( nullptr, nullptr, 0, TIMER_ALL_ACCESS );
    }
    ~SpinSleeper() { if ( m_hTimer ) CloseHandle( m_hTimer ); }
    SpinSleeper( const SpinSleeper & ) = delete;
    SpinSleeper &operator=( const SpinSleeper & ) = delete;

    // Waits toward llUs from now, at most llMaxSleepUs asleep per call (so the caller sees its flags):
    // returns early after a sleep, the caller works out what is left and calls again
    void Wait( long long llUs, long long llMaxSleepUs = 1000 )
    {
        if ( llUs <= 0 ) return;
        if ( !m_hTimer || llUs <= m_llSlackUs + MinSleepUs )
        {
            for ( long long llEnd = Timer::NowMicroSecs() + llUs; Timer::NowMicroSecs() < llEnd; ) YieldProcessor();
            return;
        }
        long long llAsk = std::min( llMaxSleepUs, llUs - m_llSlackUs );
        long long t0 = Timer::NowMicroSecs();
        LARGE_INTEGER li;
        li.QuadPart = -llAsk * 10;
        if ( !SetWaitableTimer( m_hTimer, &li, 0, nullptr, nullptr, FALSE ) )
        {
            CloseHandle( m_hTimer );    // (spins from now on)
            m_hTimer = nullptr;
            return;
        }
        WaitForSingleObject( m_hTimer, INFINITE );
        Learn( Timer::NowMicroSecs() - t0 - llAsk );
    }

    long long SlackUs() const { return m_llSlackUs; }

private:
    static constexpr long long MinSleepUs = 50;     // shorter sleeps are not worth a timer
    static constexpr long long MarginUs = 100;
    static constexpr long long MaxSlackUs = 4000;   // one preemption spike must not make it spin for ever

    // The overshoot (Windows ~0.1-0.5 ms, Wine 1-2 ms: wineserver rounds to whole ms): a worse one at
    // once, a better one slowly, so a rare late wake is still covered for a while
    void Learn( long long llOverUs )
    {
        long long llTarget = std::clamp( std::max( 0LL, llOverUs ) + MarginUs, MarginUs, MaxSlackUs );
        m_llSlackUs = llTarget > m_llSlackUs ? llTarget : m_llSlackUs - ( m_llSlackUs - llTarget ) / 32;
    }

    HANDLE m_hTimer = nullptr;
    long long m_llSlackUs = 2000;   // until measured: safe for Wine
};
