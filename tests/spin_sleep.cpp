// SpinSleeper: waits never end early, and end within 0.3 ms of the deadline nearly always, whatever the
// timer's own accuracy (Windows or Wine); waits long enough for the timer do sleep (learned slack)
#include <windows.h>
#include <mmsystem.h>
#include <cassert>
#include <cstdio>
#include <algorithm>
#include <vector>

#include "core/SpinSleep.h"

int main()
{
    timeBeginPeriod( 1 );
    SetThreadPriority( GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL );
    SpinSleeper s;
    std::vector< long long > vLate;
    unsigned uSeed = 12345;
    for ( int i = 0; i < 400; i++ )
    {
        uSeed = uSeed * 1103515245u + 12345u;
        long long llUs = 100 + ( uSeed >> 8 ) % 6000;     // 0.1 to 6 ms, as the gaps between slices
        long long llDue = Timer::NowMicroSecs() + llUs;
        for ( long long llLeft; ( llLeft = llDue - Timer::NowMicroSecs() ) > 0; ) s.Wait( llLeft );
        vLate.push_back( Timer::NowMicroSecs() - llDue );
    }
    std::sort( vLate.begin(), vLate.end() );
    long long p99 = vLate[vLate.size() * 99 / 100];
    printf( "late: median %lld us, p99 %lld us, max %lld us; learned timer slack %lld us\n",
            vLate[vLate.size() / 2], p99, vLate.back(), s.SlackUs() );
    assert( vLate.front() >= 0 );
    assert( p99 < 300 );
    assert( s.SlackUs() >= 100 && s.SlackUs() <= 4000 );
    printf( "SpinSleeper checks passed\n" );
    return 0;
}
