// MIDI ports (meta FF 21): the loader marks each track's events from its port events on, and playback
// gives every message its port (bits 24-30), the chase included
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

int wmain()
{
    std::vector< uint8_t > file = { 'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1, 0, 3, 0, 96 };
    Track( file, { 0, 0x90, 60, 100, 96, 0x80, 60, 0 } );                                   // no port event: port 0
    Track( file, { 0, 0xFF, 0x21, 1, 1, 0, 0xB0, 7, 90, 0, 0x90, 61, 100,                   // port 1...
                   96, 0xFF, 0x21, 1, 2, 0, 0x80, 61, 0 } );                                // ...then 2, from tick 96
    Track( file, { 0, 0xFF, 0x21, 1, 20, 0, 0x90, 62, 100, 96, 0x80, 62, 0 } );             // port 20 (KDMAPI only)
    LoadProgress progress;
    LoadStats stats;
    std::wstring error;
    auto song = Loader::LoadMemory( file.data(), file.size(), 2, progress, stats, error );
    assert( song );
    assert( song->vTrackPorts.size() == 3 && song->vTrackPorts[0].empty() && song->vTrackPorts[1].size() == 2 );
    assert( song->PortAt( 0, 0 ) == 0 && song->PortAt( 1, 0 ) == 1 && song->PortAt( 1, 1 ) == 2 && song->PortAt( 2, 1 ) == 20 );
    assert( song->uPortMask == 0b111 );     // ports 0, 1, 2 (20 is past the settings' 16)

    PlaybackDecoder decoder( *song );
    decoder.Reset( 0 );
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
    const std::vector< uint32_t > want = { 0x00643C90, 0x015A07B0, 0x01643D90, 0x14643E90,     // tick 0
                                           0x00003C80, 0x02003D80, 0x14003E80 };                 // tick 96
    assert( out == want );

    // A seek resets every port the song uses, and chases the volume on port 1
    std::vector< uint32_t > chase;
    decoder.Seek( 1, 0, chase );
    for ( uint32_t port : { 0u, 1u, 2u } )
        assert( std::count( chase.begin(), chase.end(), 0x7BB0 | port << 24 ) == 1 );
    assert( std::count( chase.begin(), chase.end(), 0x015A07B0u ) == 1 );
    assert( std::count( chase.begin(), chase.end(), 0x016407B0u ) == 0 );   // (the default volume only where there is none)
    assert( std::count( chase.begin(), chase.end(), 0x006407B0u ) == 1 );
    std::puts( "MIDI port checks passed" );
    return 0;
}
