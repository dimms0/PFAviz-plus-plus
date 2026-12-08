// The ports' output: each message to its port's device without the port, ports with none (or past 15)
// dropped on WinMM, every port to the one device with KDMAPI (Maestro: keeping the port); several devices send from threads
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include "audio/MidiOutput.cpp"

Config &Config::GetConfig() { std::abort(); }

class CaptureOutput : public MidiOutput
{
public:
    explicit CaptureOutput( std::vector< uint32_t > &v ) : m_v( v ) {}
    void Send( uint32_t uMsg ) override { m_v.push_back( uMsg ); }
    const std::wstring &Name() const override { static const std::wstring s = L"Capture"; return s; }
private:
    std::vector< uint32_t > &m_v;
};

static std::unique_ptr< MidiOutput > Ports( std::vector< std::vector< uint32_t > > &got, const int *aOut, bool bAll )
{
    std::vector< std::unique_ptr< MidiOutput > > v;
    for ( auto &g : got ) v.push_back( std::make_unique< CaptureOutput >( g ) );
    return std::make_unique< PortsOutput >( std::move( v ), aOut, bAll, L"n", L"k" );
}

int main()
{
    const uint32_t msgs[] = { 0x00643C90, 0x01643D90, 0x02643E90, 0x03643F90, 0x14644090, 0x00003C80 };
    int aOut[16];
    std::fill( aOut, aOut + 16, -1 );
    {
        // One WinMM device on port 0: the others are not played
        std::vector< std::vector< uint32_t > > got( 1 );
        aOut[0] = 0;
        Ports( got, aOut, false )->SendBatch( msgs, 6 );
        assert( ( got[0] == std::vector< uint32_t >{ 0x643C90, 0x003C80 } ) );
    }
    {
        // KDMAPI: every port, the port taken off
        std::vector< std::vector< uint32_t > > got( 1 );
        Ports( got, aOut, true )->SendBatch( msgs, 6 );
        assert( ( got[0] == std::vector< uint32_t >{ 0x643C90, 0x643D90, 0x643E90, 0x643F90, 0x644090, 0x003C80 } ) );
    }
    {
        // Maestro: every port, each keeping its port (the engine drops those past its own)
        std::vector< std::vector< uint32_t > > got( 1 );
        std::vector< std::unique_ptr< MidiOutput > > v;
        v.push_back( std::make_unique< CaptureOutput >( got[0] ) );
        PortsOutput( std::move( v ), aOut, true, L"n", L"k", true ).SendBatch( msgs, 6 );
        assert( ( got[0] == std::vector< uint32_t >( msgs, msgs + 6 ) ) );
    }
    {
        // Two devices: ports 0 and 2 share one, port 1 the other, port 3 none; in order on each
        std::vector< std::vector< uint32_t > > got( 2 );
        aOut[0] = 0; aOut[1] = 1; aOut[2] = 0;
        {
            auto out = Ports( got, aOut, false );
            for ( int i = 0; i < 1000; i++ ) out->SendBatch( msgs, 6 );
            out->AllNotesOff();
        }   // (released: every thread sends what it holds first)
        assert( got[0].size() == 3000 + 32 && got[1].size() == 1000 + 32 );
        for ( int i = 0; i < 1000; i++ )
        {
            assert( got[0][i * 3] == 0x643C90 && got[0][i * 3 + 1] == 0x643E90 && got[0][i * 3 + 2] == 0x003C80 );
            assert( got[1][i] == 0x643D90 );
        }
        assert( got[0][3000] == 0x7BB0 && got[1][1000] == 0x7BB0 );
    }
    std::puts( "MIDI port output checks passed" );
    return 0;
}
