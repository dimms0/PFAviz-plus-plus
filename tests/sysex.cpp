// SysEx: the loader keeps it (F0 with its F0, F7 escapes as they are, an empty F7 dropped) with its time
// and port, and playback sends it as a marker in its place, before the channel events of its tick, after
// the last of them too; a seek sends every SysEx before the target ahead of the controller chase
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <vector>

#include "audio/PlaybackDecoder.h"
#include "song/Loader.h"

static void Track( std::vector< uint8_t > &file, std::vector< uint8_t > track )
{
    track.insert( track.end(), { 0, 0xFF, 0x2F, 0 } );
    file.insert( file.end(), { 'M', 'T', 'r', 'k' } );
    for ( int shift = 24; shift >= 0; shift -= 8 ) file.push_back( (uint8_t)( track.size() >> shift ) );
    file.insert( file.end(), track.begin(), track.end() );
}

static std::vector< uint32_t > Drain( PlaybackDecoder &decoder )
{
    PlaybackDecoder::Params p;
    std::vector< uint32_t > out;
    for ( ;; )
    {
        uint32_t a[64];
        long long llDue;
        size_t n = decoder.Fill( a, 64, LLONG_MAX - 1, 0, p, llDue );
        out.insert( out.end(), a, a + n );
        if ( !n && llDue == LLONG_MAX ) break;
    }
    return out;
}

int wmain()
{
    std::vector< uint8_t > file = { 'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1, 0, 2, 0, 96 };
    Track( file, { 0, 0xB0, 7, 90,                                  // tick 0: the volume, after the GM reset of the same tick
                   0, 0xF0, 5, 0x7E, 0x7F, 0x09, 0x01, 0xF7,       //   (track order puts it first: its tick's channel events follow)
                   48, 0xF0, 3, 0x41, 0x10, 0xF7,                   // tick 48: no channel event there
                   48, 0x90, 60, 100,                               // tick 96
                   48, 0x80, 60, 0,                                 // tick 144
                   0, 0xF7, 0,                                      //   an empty escape: dropped
                   48, 0xF7, 1, 0xF8 } );                           // tick 192: past the last channel event
    Track( file, { 0, 0xFF, 0x21, 1, 1,                             // port 1
                   96, 0xF0, 2, 0x43, 0xF7, 0, 0x91, 61, 100,       // tick 96: SysEx, then a note
                   48, 0x81, 61, 0 } );
    LoadProgress progress;
    LoadStats stats;
    std::wstring error;
    auto song = Loader::LoadMemory( file.data(), file.size(), 2, progress, stats, error );
    assert( song );
    const std::vector< SysExEvent > &v = song->vSysEx;
    assert( v.size() == 4 );
    assert( ( v[0].data == std::vector< uint8_t >{ 0xF0, 0x7E, 0x7F, 0x09, 0x01, 0xF7 } ) && v[0].llTime == 0 && v[0].uPort == 0 );
    assert( ( v[1].data == std::vector< uint8_t >{ 0xF0, 0x41, 0x10, 0xF7 } ) && v[1].llTime == 250000 );
    assert( ( v[2].data == std::vector< uint8_t >{ 0xF0, 0x43, 0xF7 } ) && v[2].llTick == 96 && v[2].uTrack == 1 && v[2].uPort == 1 );
    assert( ( v[3].data == std::vector< uint8_t >{ 0xF8 } ) && v[3].llTime == 1000000 );

    PlaybackDecoder decoder( *song );
    decoder.Reset( 0 );
    auto M = PlaybackDecoder::SysExMarker;
    const std::vector< uint32_t > want = { M( 0 ), 0x005A07B0,                         // tick 0
                                           M( 1 ),                                     // tick 48
                                           M( 2 ), 0x00643C90, 0x01643D91,             // tick 96
                                           0x00003C80, 0x01003D81,                     // tick 144
                                           M( 3 ) };                                   // tick 192
    assert( Drain( decoder ) == want );

    // A seek between ticks 0 and 48: the GM reset, then the chase; tick 48's SysEx comes first after it
    std::vector< uint32_t > chase;
    decoder.Seek( 100000, 0, chase );
    auto itReset = std::find( chase.begin(), chase.end(), M( 0 ) );
    auto itChase = std::find( chase.begin(), chase.end(), 0x005A07B0u );
    assert( itReset != chase.end() && itChase != chase.end() && itReset < itChase );
    assert( std::count( chase.begin(), chase.end(), M( 1 ) ) == 0 );
    std::vector< uint32_t > rest = Drain( decoder );
    assert( !rest.empty() && rest[0] == M( 1 ) );
    std::puts( "SysEx checks passed" );
    return 0;
}
