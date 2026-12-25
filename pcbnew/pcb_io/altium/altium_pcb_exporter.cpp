/*
 * This program source code file is part of KiCad, a free EDA CAD application.
 *
 * Copyright The KiCad Developers, see AUTHORS.txt for contributors.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 3
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "altium_pcb_exporter.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <wx/filename.h>
#include <wx/file.h>
#include <zlib.h>

#include <base_units.h>
#include <common.h>
#include <embedded_files.h>
#include <filename_resolver.h>
#include <project.h>
#include <project_pcb.h>
#include <board.h>
#include <footprint.h>
#include <layer_ids.h>
#include <pad.h>
#include <pcb_field.h>
#include <pcb_shape.h>
#include <pcb_text.h>
#include <pcb_track.h>
#include <zone.h>
#include <geometry/shape_poly_set.h>
#include <io/altium/altium_compound_file_writer.h>

namespace
{

class BUF
{
public:
    std::vector<uint8_t> data;

    void U8( uint8_t aVal ) { data.push_back( aVal ); }

    void U16( uint16_t aVal )
    {
        data.push_back( static_cast<uint8_t>( aVal & 0xFF ) );
        data.push_back( static_cast<uint8_t>( ( aVal >> 8 ) & 0xFF ) );
    }

    void U32( uint32_t aVal )
    {
        data.push_back( static_cast<uint8_t>( aVal & 0xFF ) );
        data.push_back( static_cast<uint8_t>( ( aVal >> 8 ) & 0xFF ) );
        data.push_back( static_cast<uint8_t>( ( aVal >> 16 ) & 0xFF ) );
        data.push_back( static_cast<uint8_t>( ( aVal >> 24 ) & 0xFF ) );
    }

    void I32( int32_t aVal ) { U32( static_cast<uint32_t>( aVal ) ); }

    void F64( double aVal )
    {
        uint64_t u;
        static_assert( sizeof( u ) == sizeof( aVal ), "double size" );
        std::memcpy( &u, &aVal, sizeof( u ) );
        for( int ii = 0; ii < 8; ++ii )
            data.push_back( static_cast<uint8_t>( ( u >> ( ii * 8 ) ) & 0xFF ) );
    }

    void Bytes( const void* aData, size_t aLen )
    {
        const uint8_t* p = static_cast<const uint8_t*>( aData );
        data.insert( data.end(), p, p + aLen );
    }

    void Str8( const std::string& aStr )
    {
        size_t len = std::min<size_t>( aStr.size(), 255 );
        U8( static_cast<uint8_t>( len ) );
        Bytes( aStr.data(), len );
    }

    void Append( const BUF& aOther ) { data.insert( data.end(), aOther.data.begin(), aOther.data.end() ); }
};

using PROPS = std::vector<std::pair<std::string, std::string>>;

std::string Utf8( const wxString& aStr )
{
    wxScopedCharBuffer buf = aStr.utf8_str();
    return std::string( buf.data(), buf.length() );
}

void AddProp( PROPS& aProps, const std::string& aKey, const std::string& aVal )
{
    aProps.emplace_back( aKey, aVal );
}

void AddPropW( PROPS& aProps, const std::string& aKey, const wxString& aVal )
{
    std::string utf8 = Utf8( aVal );
    aProps.emplace_back( aKey, utf8 );

    if( !aVal.IsAscii() )
        aProps.emplace_back( "%UTF8%" + aKey, utf8 );
}

std::string FormatDouble( double aVal )
{
    char buf[64];
    std::snprintf( buf, sizeof( buf ), "%.6f", aVal ); // format:allow
    return buf;
}

std::string FormatMil( int aIU, bool aNegate = false )
{
    double mm = pcbIUScale.IUTomm( aIU );
    if( aNegate )
        mm = -mm;
    char buf[64];
    std::snprintf( buf, sizeof( buf ), "%.6fmil", mm * 39.37007874015748 ); // format:allow
    return buf;
}

int32_t ToRaw( int aIU )
{
    return static_cast<int32_t>( std::llround( pcbIUScale.IUTomm( aIU ) * 393700.7874015748 ) );
}

int32_t ToRawMM( double aMM )
{
    return static_cast<int32_t>( std::llround( aMM * 393700.7874015748 ) );
}

std::vector<uint8_t> MakePropRecord( const PROPS& aProps )
{
    std::string s;
    s.reserve( 256 );

    for( const auto& [key, val] : aProps )
    {
        s.push_back( '|' );
        s += key;
        s.push_back( '=' );
        s += val;
    }

    s.push_back( '\0' );

    BUF buf;
    buf.U32( static_cast<uint32_t>( s.size() ) );
    buf.Bytes( s.data(), s.size() );
    return buf.data;
}

// Altium layer mapping -------------------------------------------------------
struct LAYER_MAP
{
    int         id6;
    uint32_t    id7;
    const char* propName;
};

thread_local std::map<PCB_LAYER_ID, LAYER_MAP>     g_layerOverrides;
thread_local std::map<PCB_LAYER_ID, std::string>   g_layerPropNames;
thread_local std::map<int, std::string>            g_mechLayerNames;
thread_local std::set<int>                         g_enabledMech;
thread_local std::map<int, std::string>            g_nonCopperNames; // keyed by Altium legacy id 33..56
thread_local std::set<PCB_LAYER_ID>                g_usedLayers;
thread_local bool                                  g_legacyV5 = false;

LAYER_MAP MapLayer( PCB_LAYER_ID aLayer )
{
    auto it = g_layerOverrides.find( aLayer );
    if( it != g_layerOverrides.end() )
        return it->second;

    switch( aLayer )
    {
    case F_Cu:      return { 1, 0x01000001, "TOP" };
    case B_Cu:      return { 32, 0x0100FFFF, "BOTTOM" };
    case F_SilkS:   return { 33, 0x01030006, "TOPOVERLAY" };
    case B_SilkS:   return { 34, 0x01030007, "BOTTOMOVERLAY" };
    case F_Paste:   return { 35, 0x01030008, "TOPPASTE" };
    case B_Paste:   return { 36, 0x01030009, "BOTTOMPASTE" };
    case F_Mask:    return { 37, 0x0103000A, "TOPSOLDER" };
    case B_Mask:    return { 38, 0x0103000B, "BOTTOMSOLDER" };
    case Edge_Cuts: return { 56, 0x0103000D, "KEEPOUT" };
    case Margin:    return { 57, 0x01020001, "MECHANICAL1" };
    case Dwgs_User: return { 58, 0x01020002, "MECHANICAL2" };
    case Cmts_User: return { 59, 0x01020003, "MECHANICAL3" };
    case Eco1_User: return { 60, 0x01020004, "MECHANICAL4" };
    case Eco2_User: return { 61, 0x01020005, "MECHANICAL5" };
    case F_CrtYd:   return { 62, 0x01020006, "MECHANICAL6" };
    case B_CrtYd:   return { 63, 0x01020007, "MECHANICAL7" };
    case F_Fab:     return { 64, 0x01020008, "MECHANICAL8" };
    case B_Fab:     return { 65, 0x01020009, "MECHANICAL9" };
    default: break;
    }

    if( aLayer >= In1_Cu && aLayer <= In30_Cu )
    {
        int idx = static_cast<int>( aLayer - In1_Cu ) / 2 + 1; // 1..30
        int legacy = 1 + idx;
        return { legacy, 0x01000000u + static_cast<uint32_t>( legacy ), nullptr };
    }

    if( aLayer >= User_1 && aLayer <= User_17 )
    {
        int idx = static_cast<int>( aLayer - User_1 ) / 2 + 1; // 1..17
        int mech = 9 + idx;
        if( mech <= 16 )
            return { 56 + mech, 0x01020000u + static_cast<uint32_t>( mech ), nullptr };
    }

    return { 56, 0x0103000D, "KEEPOUT" };
}

std::string LayerPropName( PCB_LAYER_ID aLayer )
{
    auto pn = g_layerPropNames.find( aLayer );
    if( pn != g_layerPropNames.end() )
        return pn->second;

    LAYER_MAP m = MapLayer( aLayer );
    if( m.propName )
        return m.propName;

    if( aLayer >= In1_Cu && aLayer <= In30_Cu )
    {
        int idx = static_cast<int>( aLayer - In1_Cu ) / 2 + 1;
        if( idx >= 1 && idx <= 30 )
            return "MID" + std::to_string( idx );
    }

    if( aLayer >= User_1 && aLayer <= User_17 )
    {
        int idx = static_cast<int>( aLayer - User_1 ) / 2 + 1;
        int mech = 9 + idx;
        if( mech >= 1 && mech <= 16 )
            return "MECHANICAL" + std::to_string( mech );
    }

    return "KEEPOUT";
}

std::string LayerDisplayName( PCB_LAYER_ID aLayer )
{
    if( aLayer == F_Cu )
        return "Top Layer";
    if( aLayer == B_Cu )
        return "Bottom Layer";
    if( aLayer >= In1_Cu && aLayer <= In30_Cu )
    {
        int idx = static_cast<int>( aLayer - In1_Cu ) / 2 + 1;
        return "Mid-Layer " + std::to_string( idx );
    }
    return "Mid-Layer 1";
}

std::string FormatFixedValue( double aVal, int aPrec )
{
    char fmt[16];
    std::snprintf( fmt, sizeof( fmt ), "%%.%df", aPrec ); // format:allow
    char buf[64];
    std::snprintf( buf, sizeof( buf ), fmt, aVal ); // format:allow
    return buf;
}

std::string FormatMil4( int aIU, bool aNegate = false )
{
    double mm = pcbIUScale.IUTomm( aIU );
    if( aNegate )
        mm = -mm;
    char buf[64];
    std::snprintf( buf, sizeof( buf ), "%.4fmil", mm * 39.37007874015748 ); // format:allow
    return buf;
}

std::string SecName( const std::string& aName )
{
    if( !g_legacyV5 )
        return aName;
    if( aName == "ShapeBasedRegions6" )
        return "Regions";
    if( aName == "ShapeBasedComponentBodies6" || aName == "Models" || aName == "ModelsNoEmbed" )
        return std::string();
    if( aName.size() > 1 && aName.back() == '6' )
        return aName.substr( 0, aName.size() - 1 );
    return aName;
}

std::string MakeGuidString( const std::string& aSeed )
{
    uint64_t h1 = 1469598103934665603ULL;
    uint64_t h2 = 1099511628211ULL;

    for( unsigned char c : aSeed )
    {
        h1 ^= c;
        h1 *= 1099511628211ULL;
        h2 = ( h2 ^ static_cast<uint64_t>( c + 0x9E ) ) * 1099511628211ULL;
    }

    h1 ^= h1 >> 30;
    h1 *= 0xBF58476D1CE4E5B9ULL;
    h1 ^= h1 >> 27;
    h1 *= 0x94D049BB133111EBULL;
    h1 ^= h1 >> 31;

    h2 ^= h2 >> 30;
    h2 *= 0xBF58476D1CE4E5B9ULL;
    h2 ^= h2 >> 27;
    h2 *= 0x94D049BB133111EBULL;
    h2 ^= h2 >> 31;

    char buf[64];
    std::snprintf( buf, sizeof( buf ), "{%08X-%04X-%04X-%04X-%012llX}",
                   static_cast<unsigned>( h1 & 0xFFFFFFFFULL ),
                   static_cast<unsigned>( ( h1 >> 32 ) & 0xFFFFULL ),
                   static_cast<unsigned>( h2 & 0xFFFFULL ),
                   static_cast<unsigned>( ( h2 >> 16 ) & 0xFFFFULL ),
                   static_cast<unsigned long long>( ( h2 >> 32 ) & 0xFFFFFFFFFFFFULL ) );
    return buf;
}

void ClearLayerTable()
{
    g_layerOverrides.clear();
    g_layerPropNames.clear();
    g_mechLayerNames.clear();
    g_enabledMech.clear();
    g_nonCopperNames.clear();
    g_usedLayers.clear();
}

void BuildLayerTable( BOARD* aBoard )
{
    ClearLayerTable();

    auto setFixed = [&]( PCB_LAYER_ID aLayer, int aId6, uint32_t aId7, const char* aProp )
    {
        g_layerOverrides[aLayer] = { aId6, aId7, aProp };
    };

    setFixed( F_Cu, 1, 0x01000001, "TOP" );
    setFixed( B_Cu, 32, 0x0100FFFF, "BOTTOM" );

    for( int ii = 1; ii <= 30; ++ii )
    {
        PCB_LAYER_ID kl = static_cast<PCB_LAYER_ID>(
                static_cast<int>( In1_Cu ) + ( ii - 1 ) * 2 );
        int id = 1 + ii;
        g_layerOverrides[kl] = { id, 0x01000000u + static_cast<uint32_t>( id ), nullptr };
        g_layerPropNames[kl] = "MID" + std::to_string( ii );
    }

    setFixed( F_SilkS, 33, 0x01030006, "TOPOVERLAY" );
    setFixed( B_SilkS, 34, 0x01030007, "BOTTOMOVERLAY" );
    setFixed( F_Paste, 35, 0x01030008, "TOPPASTE" );
    setFixed( B_Paste, 36, 0x01030009, "BOTTOMPASTE" );
    setFixed( F_Mask, 37, 0x0103000A, "TOPSOLDER" );
    setFixed( B_Mask, 38, 0x0103000B, "BOTTOMSOLDER" );
    setFixed( Edge_Cuts, 56, 0x0103000D, "KEEPOUT" );

    auto layerName = [&]( PCB_LAYER_ID aLayer ) -> std::string
    {
        wxString n = aBoard->GetLayerName( aLayer );
        if( n.IsEmpty() || n == "undefined" )
            return std::string();
        return Utf8( n );
    };

    // Technical layers keep KiCad's custom names only when the layer carries
    // elements; empty layers keep Altium's stock names and stay disabled.
    auto setTechName = [&]( int aAltId, PCB_LAYER_ID aLayer, const char* aDefault )
    {
        if( g_usedLayers.count( aLayer ) )
        {
            g_nonCopperNames[aAltId] = layerName( aLayer );
            if( g_nonCopperNames[aAltId].empty() )
                g_nonCopperNames[aAltId] = aDefault;
        }
        else
        {
            g_nonCopperNames[aAltId] = aDefault;
        }
    };
    setTechName( 33, F_SilkS, "Top Overlay" );
    setTechName( 34, B_SilkS, "Bottom Overlay" );
    setTechName( 35, F_Paste, "Top Paste" );
    setTechName( 36, B_Paste, "Bottom Paste" );
    setTechName( 37, F_Mask, "Top Solder" );
    setTechName( 38, B_Mask, "Bottom Solder" );
    setTechName( 56, Edge_Cuts, "Keep-Out Layer" );

    auto isFixedNonCopper = []( PCB_LAYER_ID aLayer ) -> bool
    {
        return aLayer == F_SilkS || aLayer == B_SilkS
            || aLayer == F_Paste || aLayer == B_Paste
            || aLayer == F_Mask || aLayer == B_Mask
            || aLayer == Edge_Cuts;
    };

    auto parseMechName = []( const std::string& aName ) -> int
    {
        std::string low = aName;
        std::transform( low.begin(), low.end(), low.begin(),
                        []( unsigned char c ) { return static_cast<char>( std::tolower( c ) ); } );
        const std::string prefix = "mechanical ";
        if( low.rfind( prefix, 0 ) != 0 )
            return 0;
        std::string tail = low.substr( prefix.size() );
        if( tail.empty() )
            return 0;
        for( char c : tail )
        {
            if( c < '0' || c > '9' )
                return 0;
        }
        int n = std::atoi( tail.c_str() );
        return ( n >= 1 && n <= 32 ) ? n : 0;
    };

    // Determine which layers actually carry elements in this PCB.  Empty layers
    // (especially unused user/mechanical layers) are not mapped or enabled in the
    // exported Altium board.
    auto markUsed = [&]( PCB_LAYER_ID aLayer )
    {
        if( aLayer >= 0 && aLayer < PCB_LAYER_ID_COUNT )
            g_usedLayers.insert( aLayer );
    };

    for( const PCB_TRACK* track : aBoard->Tracks() )
    {
        if( track->Type() == PCB_VIA_T )
        {
            LSET ls = track->GetLayerSet();
            for( int ii = 0; ii < PCB_LAYER_ID_COUNT; ++ii )
            {
                PCB_LAYER_ID layer = static_cast<PCB_LAYER_ID>( ii );
                if( IsCopperLayer( layer ) && aBoard->IsLayerEnabled( layer )
                    && ls.Contains( layer ) )
                {
                    markUsed( layer );
                }
            }
        }
        else
        {
            markUsed( track->GetLayer() );
        }
    }

    bool hasTopModel = false;
    bool hasBottomModel = false;

    for( const FOOTPRINT* fp : aBoard->Footprints() )
    {
        for( const PAD* pad : fp->Pads() )
        {
            LSET ls = pad->GetLayerSet();
            for( int ii = 0; ii < PCB_LAYER_ID_COUNT; ++ii )
            {
                PCB_LAYER_ID layer = static_cast<PCB_LAYER_ID>( ii );
                if( !ls.Contains( layer ) )
                    continue;
                if( IsCopperLayer( layer ) && !aBoard->IsLayerEnabled( layer ) )
                    continue;
                markUsed( layer );
            }
        }

        for( const BOARD_ITEM* item : fp->GraphicalItems() )
        {
            if( item->Type() == PCB_SHAPE_T )
                markUsed( static_cast<const PCB_SHAPE*>( item )->GetLayer() );
            else if( item->Type() == PCB_TEXT_T )
            {
                const PCB_TEXT* text = static_cast<const PCB_TEXT*>( item );
                if( text->IsVisible() )
                    markUsed( text->GetLayer() );
            }
        }

        for( const PCB_FIELD* field : fp->GetFields() )
        {
            if( field && field->IsVisible() && !field->GetText().IsEmpty() )
                markUsed( field->GetLayer() );
        }

        for( const FP_3DMODEL& model : fp->Models() )
        {
            if( !model.m_Show || model.m_Filename.IsEmpty() )
                continue;
            if( fp->IsFlipped() )
                hasBottomModel = true;
            else
                hasTopModel = true;
        }
    }

    for( const BOARD_ITEM* item : aBoard->Drawings() )
    {
        if( item->Type() == PCB_SHAPE_T )
            markUsed( static_cast<const PCB_SHAPE*>( item )->GetLayer() );
        else if( item->Type() == PCB_TEXT_T )
        {
            const PCB_TEXT* text = static_cast<const PCB_TEXT*>( item );
            if( text->IsVisible() )
                markUsed( text->GetLayer() );
        }
    }

    for( const ZONE* zone : aBoard->Zones() )
    {
        LSET ls = zone->GetLayerSet();
        for( int ii = 0; ii < PCB_LAYER_ID_COUNT; ++ii )
        {
            PCB_LAYER_ID layer = static_cast<PCB_LAYER_ID>( ii );
            if( IsCopperLayer( layer ) && !aBoard->IsLayerEnabled( layer ) )
                continue;
            if( ls.Contains( layer ) )
                markUsed( layer );
        }
    }

    std::vector<PCB_LAYER_ID> pending;
    for( PCB_LAYER_ID layer : g_usedLayers )
    {
        if( !aBoard->IsLayerEnabled( layer ) )
            continue;
        if( IsCopperLayer( layer ) || isFixedNonCopper( layer ) )
            continue;
        pending.push_back( layer );
    }

    std::map<int, PCB_LAYER_ID> assigned;
    std::map<PCB_LAYER_ID, int> assignedOf;

    auto assignMech = [&]( PCB_LAYER_ID aLayer, int aDesired )
    {
        int n = aDesired;
        if( n < 1 || n > 32 || assigned.count( n ) )
            n = 0;
        if( n == 0 )
        {
            for( int candidate = 10; candidate <= 32; ++candidate )
            {
                if( !assigned.count( candidate ) )
                {
                    n = candidate;
                    break;
                }
            }
        }
        if( n == 0 )
        {
            for( int candidate = 1; candidate <= 32; ++candidate )
            {
                if( !assigned.count( candidate ) )
                {
                    n = candidate;
                    break;
                }
            }
        }
        if( n != 0 )
        {
            assigned[n] = aLayer;
            assignedOf[aLayer] = n;
        }
    };

    // Pass 1: honour explicit "Mechanical N" layer names (Altium naming project).
    for( PCB_LAYER_ID layer : pending )
    {
        int mech = parseMechName( layerName( layer ) );
        if( mech != 0 )
            assignMech( layer, mech );
    }

    // Pass 2: map remaining KiCad user/technical layers into free mechanical slots.
    for( PCB_LAYER_ID layer : pending )
    {
        if( assignedOf.count( layer ) )
            continue;

        int desired = 0;
        switch( layer )
        {
        case Margin:    desired = 1; break;
        case Dwgs_User: desired = 2; break;
        case Cmts_User: desired = 3; break;
        case Eco1_User: desired = 4; break;
        case Eco2_User: desired = 5; break;
        case F_CrtYd:   desired = 6; break;
        case B_CrtYd:   desired = 7; break;
        case F_Fab:     desired = 8; break;
        case B_Fab:     desired = 9; break;
        default:
            if( layer >= User_1 && layer <= User_17 )
            {
                int idx = static_cast<int>( layer - User_1 ) / 2 + 1;
                desired = 9 + idx;
            }
            break;
        }
        assignMech( layer, desired );
    }

    for( const auto& [mech, layer] : assigned )
    {
        std::string name = layerName( layer );
        if( name.empty() )
            name = "Mechanical " + std::to_string( mech );

        // >=17 uses the V7 saved layer id; legacy layer byte is the placeholder 72.
        int legacy = ( mech <= 16 ) ? ( 56 + mech ) : 72;
        g_layerOverrides[layer] = { legacy, 0x01020000u + static_cast<uint32_t>( mech ), nullptr };
        g_layerPropNames[layer] = "MECHANICAL" + std::to_string( mech );
        g_mechLayerNames[mech] = name;
        g_enabledMech.insert( mech );
    }

    // Component bodies are placed on Mechanical 13/14; only enable the side
    // that actually has a 3D model or an element.
    if( hasTopModel || g_usedLayers.count( User_4 ) )
    {
        g_enabledMech.insert( 13 );
        if( !g_mechLayerNames.count( 13 ) )
            g_mechLayerNames[13] = "Mechanical 13";
    }
    if( hasBottomModel )
    {
        g_enabledMech.insert( 14 );
        if( !g_mechLayerNames.count( 14 ) )
            g_mechLayerNames[14] = "Mechanical 14";
    }
}

std::string CopperAltName( const BOARD* aBoard, PCB_LAYER_ID aLayer, const std::string& aDefault,
                           int aIndex )
{
    wxString n = aBoard->GetLayerName( aLayer );
    std::string s = Utf8( n );
    if( s.empty() || s == "undefined" )
        return aDefault;
    return s;
}

std::string NonCopperName( int aAltId, const std::string& aDefault )
{
    auto it = g_nonCopperNames.find( aAltId );
    if( it != g_nonCopperNames.end() && !it->second.empty() )
        return it->second;
    return aDefault;
}

std::string MechName( int aMech, const std::string& aDefault )
{
    auto it = g_mechLayerNames.find( aMech );
    if( it != g_mechLayerNames.end() && !it->second.empty() )
        return it->second;
    return aDefault;
}

std::string V7LayerName( uint32_t aV7, const BOARD* aBoard, const std::string& aDefault )
{
    if( aV7 == 0x01000001u )
        return CopperAltName( aBoard, F_Cu, "Top Layer", 1 );
    if( aV7 == 0x0100FFFFu )
        return CopperAltName( aBoard, B_Cu, "Bottom Layer", 32 );
    if( aV7 > 0x01000000u && aV7 < 0x01000020u )
    {
        int legacy = static_cast<int>( aV7 - 0x01000000u ); // 2..31
        int idx = legacy - 1;
        PCB_LAYER_ID kl = static_cast<PCB_LAYER_ID>(
                static_cast<int>( In1_Cu ) + ( idx - 1 ) * 2 );
        return CopperAltName( aBoard, kl, "Mid-Layer " + std::to_string( idx ), legacy );
    }
    if( aV7 >= 0x01020000u && aV7 <= 0x01020020u )
        return MechName( static_cast<int>( aV7 - 0x01020000u ),
                         "Mechanical " + std::to_string( aV7 - 0x01020000u ) );
    if( aV7 == 0x01030006u ) return NonCopperName( 33, "Top Overlay" );
    if( aV7 == 0x01030007u ) return NonCopperName( 34, "Bottom Overlay" );
    if( aV7 == 0x01030008u ) return NonCopperName( 35, "Top Paste" );
    if( aV7 == 0x01030009u ) return NonCopperName( 36, "Bottom Paste" );
    if( aV7 == 0x0103000Au ) return NonCopperName( 37, "Top Solder" );
    if( aV7 == 0x0103000Bu ) return NonCopperName( 38, "Bottom Solder" );
    if( aV7 == 0x0103000Du ) return NonCopperName( 56, "Keep-Out Layer" );
    return aDefault;
}

void AddBoardLayerStackProperties( PROPS& aProps, const BOARD* aBoard, int aCopperCount )
{
    std::vector<PCB_LAYER_ID> activeCopper;
    activeCopper.push_back( F_Cu );
    for( int ii = 1; ii <= aCopperCount - 2; ++ii )
    {
        activeCopper.push_back( static_cast<PCB_LAYER_ID>(
                static_cast<int>( In1_Cu ) + ( ii - 1 ) * 2 ) );
    }
    activeCopper.push_back( B_Cu );

    std::map<int, int> nextOf, prevOf;
    std::map<int, std::string> copperNames;

    for( size_t ii = 0; ii < activeCopper.size(); ++ii )
    {
        int id = ( ii == 0 ) ? 1 : ( ii + 1 == activeCopper.size() ? 32 : 1 + static_cast<int>( ii ) );
        nextOf[id] = ( ii + 1 < activeCopper.size() )
                             ? ( ii + 2 == activeCopper.size() ? 32 : 2 + static_cast<int>( ii ) )
                             : 0;
        prevOf[id] = ( ii > 0 ) ? ( ii == 1 ? 1 : static_cast<int>( ii ) ) : 0;

        PCB_LAYER_ID kl = activeCopper[ii];
        std::string def = LayerDisplayName( kl );
        if( kl == F_Cu ) def = "Top Layer";
        else if( kl == B_Cu ) def = "Bottom Layer";
        copperNames[id] = CopperAltName( aBoard, kl, def, id );
    }

    // Fix chain directly from active ids for consistency.
    for( size_t ii = 0; ii < activeCopper.size(); ++ii )
    {
        int id = ( ii == 0 ) ? 1 : ( ii + 1 == activeCopper.size() ? 32 : 1 + static_cast<int>( ii ) );
        nextOf[id] = 0;
        prevOf[id] = 0;
        if( ii + 1 < activeCopper.size() )
        {
            int nid = ( ii + 2 == activeCopper.size() ) ? 32 : 2 + static_cast<int>( ii );
            nextOf[id] = nid;
            prevOf[nid] = id;
        }
    }

    for( int id = 1; id <= 74; ++id )
    {
        std::string prefix = "LAYER" + std::to_string( id );
        std::string name;
        int prev = 0, next = 0;
        bool mechEnabled = false;

        if( id >= 1 && id <= 32 )
        {
            auto it = copperNames.find( id );
            if( it != copperNames.end() )
            {
                name = it->second;
                prev = prevOf[id];
                next = nextOf[id];
            }
            else
            {
                name = ( id == 1 ) ? "Top Layer"
                       : ( id == 32 ) ? "Bottom Layer"
                                      : "Mid-Layer " + std::to_string( id - 1 );
            }
        }
        else if( id >= 33 && id <= 38 )
        {
            PCB_LAYER_ID kl = ( id == 33 ) ? F_SilkS
                            : ( id == 34 ) ? B_SilkS
                            : ( id == 35 ) ? F_Paste
                            : ( id == 36 ) ? B_Paste
                            : ( id == 37 ) ? F_Mask : B_Mask;
            if( !g_usedLayers.count( kl ) )
                continue;

            const char* defaults[] = { "Top Overlay", "Bottom Overlay", "Top Paste",
                                       "Bottom Paste", "Top Solder", "Bottom Solder" };
            name = NonCopperName( id, defaults[id - 33] );
            if( id == 33 || id == 35 || id == 37 ) { prev = 0; next = 1; }
            else { prev = 32; next = 0; }
        }
        else if( id >= 39 && id <= 54 )
            continue;
        else if( id == 55 )
            continue;
        else if( id == 56 )
        {
            if( !g_usedLayers.count( Edge_Cuts ) )
                continue;
            name = NonCopperName( 56, "Keep-Out Layer" );
        }
        else if( id >= 57 && id <= 72 )
        {
            int mech = id - 56;
            if( !g_enabledMech.count( mech ) )
                continue;
            name = MechName( mech, "Mechanical " + std::to_string( mech ) );
            mechEnabled = true;
        }
        else if( id == 73 || id == 74 )
            continue;

        AddProp( aProps, prefix + "NAME", name );
        AddProp( aProps, prefix + "PREV", std::to_string( prev ) );
        AddProp( aProps, prefix + "NEXT", std::to_string( next ) );
        AddProp( aProps, prefix + "MECHENABLED", mechEnabled ? "TRUE" : "FALSE" );
        AddProp( aProps, prefix + "COPTHICK", "1.4mil" );
        AddProp( aProps, prefix + "DIELTYPE", "0" );
        AddProp( aProps, prefix + "DIELCONST", "4.800" );
        AddProp( aProps, prefix + "DIELHEIGHT", "12.6mil" );
        AddProp( aProps, prefix + "DIELMATERIAL", "FR-4" );
    }
}

void AddLayerCatalogRows( PROPS& aProps, const BOARD* aBoard, const std::string& aPrefix )
{
    const std::string substack = "{800A80B9-F6C5-424A-AEFD-85647330F3CD}";

    const bool v8 = ( aPrefix == "LAYER_V8_" );

    auto addRow = [&]( int aIndex, uint32_t aV7, const std::string& aDefaultName,
                       int aMechNumber )
    {
        std::string p = aPrefix + std::to_string( aIndex );
        std::string sep = v8 ? "" : "_";
        std::string name = aDefaultName;
        if( aMechNumber > 0 )
            name = MechName( aMechNumber, aDefaultName );
        else
            name = V7LayerName( aV7, aBoard, aDefaultName );

        AddProp( aProps, p + sep + "ID", MakeGuidString( "layer:" + aPrefix + ":" + std::to_string( aIndex ) ) );
        AddProp( aProps, p + "_" + substack + "CONTEXT", "0" );
        AddProp( aProps, p + "_" + substack + "USEDBYPRIMS", "FALSE" );
        AddProp( aProps, p + sep + "NAME", name );
        AddProp( aProps, p + sep + "LAYERID", std::to_string( aV7 ) );
        AddProp( aProps, p + sep + "USEDBYPRIMS", "FALSE" );

        if( aMechNumber > 0 )
            AddProp( aProps, p + sep + "MECHENABLED",
                     g_enabledMech.count( aMechNumber ) > 0 ? "TRUE" : "FALSE" );
    };

    if( aPrefix == "V9_CACHE_LAYER" )
    {
        addRow( 0, 0x0103000F, "Multi-Layer", 0 );
        addRow( 1, 0x01030010, "Connections", 0 );
        addRow( 2, 0x01030011, "Background", 0 );
        addRow( 3, 0x01030012, "DRC Error Markers", 0 );
        addRow( 4, 0x0103001A, "DRC Detail Markers", 0 );
        addRow( 5, 0x01030013, "Selections", 0 );
        addRow( 6, 0x01030014, "Visible Grid 1", 0 );
        addRow( 7, 0x01030015, "Visible Grid 2", 0 );
        addRow( 8, 0x01030016, "Pad Holes", 0 );
        addRow( 9, 0x01030017, "Via Holes", 0 );
        addRow( 10, 0x01030018, "Top Pad Master", 0 );
        addRow( 11, 0x01030019, "Bottom Pad Master", 0 );
        addRow( 12, 0x01030008, "Top Paste", 0 );
        addRow( 13, 0x01030006, "Top Overlay", 0 );
        addRow( 14, 0x0103000A, "Top Solder", 0 );
        addRow( 15, 0x01000001, "Top Layer", 0 );
        addRow( 16, 0x01040001, "Dielectric 1", 0 );
        addRow( 17, 0x0100FFFF, "Bottom Layer", 0 );
        addRow( 18, 0x0103000B, "Bottom Solder", 0 );
        addRow( 19, 0x01030007, "Bottom Overlay", 0 );
        addRow( 20, 0x01030009, "Bottom Paste", 0 );

        for( int ii = 1; ii <= 30; ++ii )
        {
            int v7 = 0x01000000 + ii + 1;
            addRow( 20 + ii, static_cast<uint32_t>( v7 ),
                    "Mid-Layer " + std::to_string( ii ), 0 );
        }
        for( int ii = 1; ii <= 16; ++ii )
        {
            int v7 = 0x01010000 + ii;
            addRow( 50 + ii, static_cast<uint32_t>( v7 ),
                    "Internal Plane " + std::to_string( ii ), 0 );
        }
        addRow( 67, 0x0103000C, "Drill Guide", 0 );
        addRow( 68, 0x0103000D, "Keep-Out Layer", 0 );
        for( int ii = 1; ii <= 16; ++ii )
        {
            addRow( 68 + ii, 0x01020000 + ii,
                    "Mechanical " + std::to_string( ii ), ii );
        }
        addRow( 85, 0x0103000E, "Drill Drawing", 0 );
        for( int ii = 17; ii <= 32; ++ii )
        {
            addRow( 69 + ii, 0x01020000 + ii,
                    "Mechanical " + std::to_string( ii ), ii );
        }
    }
    else // LAYER_V8
    {
        int copperCount = std::clamp( aBoard->GetCopperLayerCount(), 2, 32 );
        std::vector<PCB_LAYER_ID> activeCopper;
        activeCopper.push_back( F_Cu );
        for( int ii = 1; ii <= copperCount - 2; ++ii )
        {
            activeCopper.push_back( static_cast<PCB_LAYER_ID>(
                    static_cast<int>( In1_Cu ) + ( ii - 1 ) * 2 ) );
        }
        activeCopper.push_back( B_Cu );

        int row = 0;
        addRow( row++, 0x01030008, "Top Paste", 0 );
        addRow( row++, 0x01030006, "Top Overlay", 0 );
        addRow( row++, 0x0103000A, "Top Solder", 0 );

        for( size_t ii = 0; ii < activeCopper.size(); ++ii )
        {
            PCB_LAYER_ID kl = activeCopper[ii];
            bool isTop = ii == 0;
            bool isBottom = ii + 1 == activeCopper.size();
            uint32_t v7 = isTop ? 0x01000001u
                          : isBottom ? 0x0100FFFFu
                                     : ( 0x01000000u + static_cast<uint32_t>( ii + 1 ) );
            std::string name = isTop ? CopperAltName( aBoard, F_Cu, "Top Layer", 1 )
                               : isBottom ? CopperAltName( aBoard, B_Cu, "Bottom Layer", 32 )
                                          : CopperAltName( aBoard, kl,
                                                           "Mid-Layer " + std::to_string( ii ), ii + 1 );
            addRow( row++, v7, name, 0 );
            if( !isBottom )
            {
                addRow( row++, 0x01040001u + static_cast<uint32_t>( ii ),
                        "Dielectric " + std::to_string( ii + 1 ), 0 );
            }
        }

        addRow( row++, 0x0103000B, "Bottom Solder", 0 );
        addRow( row++, 0x01030007, "Bottom Overlay", 0 );
        addRow( row++, 0x01030009, "Bottom Paste", 0 );
        addRow( row++, 0x0103000C, "Drill Guide", 0 );
        addRow( row++, 0x0103000D, "Keep-Out Layer", 0 );

        for( int ii = 1; ii <= 16; ++ii )
            addRow( row++, 0x01020000 + ii, "Mechanical " + std::to_string( ii ), ii );

        addRow( row++, 0x0103000E, "Drill Drawing", 0 );
        addRow( row++, 0x0103000F, "Multi-Layer", 0 );
        addRow( row++, 0x01030010, "Connections", 0 );
        addRow( row++, 0x01030011, "Background", 0 );
        addRow( row++, 0x01030012, "DRC Error Markers", 0 );
        addRow( row++, 0x01030013, "Selections", 0 );
        addRow( row++, 0x01030014, "Visible Grid 1", 0 );
        addRow( row++, 0x01030015, "Visible Grid 2", 0 );
        addRow( row++, 0x01030016, "Pad Holes", 0 );
        addRow( row++, 0x01030017, "Via Holes", 0 );
        addRow( row++, 0x01030018, "Top Pad Master", 0 );
        addRow( row++, 0x01030019, "Bottom Pad Master", 0 );
        addRow( row++, 0x0103001A, "DRC Detail Markers", 0 );

        for( int ii = 17; ii <= 32; ++ii )
            addRow( row++, 0x01020000 + ii, "Mechanical " + std::to_string( ii ), ii );
    }
}

void AddPhysicalStackProperties( PROPS& aProps, const BOARD* aBoard, int aCopperCount )
{
    const std::string substack = "{800A80B9-F6C5-424A-AEFD-85647330F3CD}";
    int rowIndex = 0;

    auto addStackRow = [&]( uint32_t aLayerId, const std::string& aName,
                            const std::vector<std::pair<std::string, std::string>>& aExtra )
    {
        std::string p = "V9_STACK_LAYER" + std::to_string( rowIndex );
        AddProp( aProps, p + "_ID",
                 MakeGuidString( "stack:" + std::to_string( rowIndex ) ) );
        AddProp( aProps, p + "_" + substack + "CONTEXT", "0" );
        AddProp( aProps, p + "_" + substack + "USEDBYPRIMS", "FALSE" );
        AddProp( aProps, p + "_NAME", aName );
        AddProp( aProps, p + "_LAYERID", std::to_string( aLayerId ) );
        AddProp( aProps, p + "_USEDBYPRIMS", "FALSE" );
        for( const auto& [k, v] : aExtra )
            AddProp( aProps, p + "_" + k, v );
        ++rowIndex;
    };

    addStackRow( 0x01030008, NonCopperName( 35, "Top Paste" ), {} );
    addStackRow( 0x01030006, NonCopperName( 33, "Top Overlay" ), {} );
    addStackRow( 0x0103000A, NonCopperName( 37, "Top Solder" ),
                 { { "COVERLAY_EXPANSION", "0mil" }, { "DIELCONST", "3.500" },
                   { "DIELHEIGHT", "0.4mil" }, { "DIELMATERIAL", "Solder Resist" },
                   { "DIELTYPE", "3" } } );

    std::vector<PCB_LAYER_ID> activeCopper;
    activeCopper.push_back( F_Cu );
    for( int ii = 1; ii <= aCopperCount - 2; ++ii )
    {
        activeCopper.push_back( static_cast<PCB_LAYER_ID>(
                static_cast<int>( In1_Cu ) + ( ii - 1 ) * 2 ) );
    }
    activeCopper.push_back( B_Cu );

    for( size_t ii = 0; ii < activeCopper.size(); ++ii )
    {
        PCB_LAYER_ID kl = activeCopper[ii];
        bool isTop = ii == 0;
        bool isBottom = ii + 1 == activeCopper.size();
        uint32_t v7 = isTop ? 0x01000001u
                      : isBottom ? 0x0100FFFFu
                                 : ( 0x01000000u + static_cast<uint32_t>( ii + 1 ) );
        std::string name = isTop ? CopperAltName( aBoard, F_Cu, "Top Layer", 1 )
                           : isBottom ? CopperAltName( aBoard, B_Cu, "Bottom Layer", 32 )
                                      : CopperAltName( aBoard, kl,
                                            "Mid-Layer " + std::to_string( ii ), ii + 1 );
        std::vector<std::pair<std::string, std::string>> extra;
        extra.emplace_back( "COPTHICK", "1.4mil" );
        if( isTop )
            extra.emplace_back( "COMPONENTPLACEMENT", "1" );
        else if( isBottom )
            extra.emplace_back( "COMPONENTPLACEMENT", "2" );
        addStackRow( v7, name, extra );

        if( !isBottom )
        {
            addStackRow( 0x01040001u + static_cast<uint32_t>( ii ),
                         "Dielectric " + std::to_string( ii + 1 ),
                         { { "DIELTYPE", "0" }, { "DIELCONST", "4.800" },
                           { "DIELHEIGHT", "12.6mil" }, { "DIELMATERIAL", "FR-4" } } );
        }
    }

    addStackRow( 0x0103000B, NonCopperName( 38, "Bottom Solder" ),
                 { { "COVERLAY_EXPANSION", "0mil" }, { "DIELCONST", "3.500" },
                   { "DIELHEIGHT", "0.4mil" }, { "DIELMATERIAL", "Solder Resist" },
                   { "DIELTYPE", "3" } } );
    addStackRow( 0x01030007, NonCopperName( 34, "Bottom Overlay" ), {} );
    addStackRow( 0x01030009, NonCopperName( 36, "Bottom Paste" ), {} );

    AddProp( aProps, "LAYERPAIR0DRILLDRAWING", "FALSE" );
    AddProp( aProps, "LAYERPAIR0DRILLGUIDE", "FALSE" );
    AddProp( aProps, "LAYERPAIR0LOW", "TOP" );
    AddProp( aProps, "LAYERPAIR0HIGH", "BOTTOM" );
    AddProp( aProps, "LAYERPAIR0SUBSTACK_0", substack );

    std::string mechTokens;
    for( int mech : g_enabledMech )
    {
        if( !mechTokens.empty() )
            mechTokens += ",";
        mechTokens += "Mechanical" + std::to_string( mech );
    }
    if( mechTokens.empty() )
        mechTokens = "Mechanical1";

    std::string set1 = "MultiLayer,TopPaste,TopOverlay,TopSolder,TopLayer,"
                       "BottomLayer,BottomSolder,BottomOverlay,BottomPaste,"
                       "DrillGuide,KeepOutLayer," + mechTokens + ",DrillDrawing";

    AddProp( aProps, "LAYERSETSCOUNT", "5" );
    AddProp( aProps, "LAYERSET1NAME", "&All Layers" );
    AddProp( aProps, "LAYERSET1LAYERS", set1 );
    AddProp( aProps, "LAYERSET1ACTIVELAYER.7", "TOP" );
    AddProp( aProps, "LAYERSET1ISCURRENT", "FALSE" );
    AddProp( aProps, "LAYERSET1ISLOCKED", "TRUE" );
    AddProp( aProps, "LAYERSET1FLIPBOARD", "FALSE" );

    AddProp( aProps, "LAYERSET2NAME", "&Signal Layers" );
    AddProp( aProps, "LAYERSET2LAYERS", "MultiLayer,TopLayer,BottomLayer" );
    AddProp( aProps, "LAYERSET2ACTIVELAYER.7", "TOP" );
    AddProp( aProps, "LAYERSET2ISCURRENT", "FALSE" );
    AddProp( aProps, "LAYERSET2ISLOCKED", "TRUE" );
    AddProp( aProps, "LAYERSET2FLIPBOARD", "FALSE" );

    AddProp( aProps, "LAYERSET3NAME", "&Plane Layers" );
    AddProp( aProps, "LAYERSET3LAYERS", "" );
    AddProp( aProps, "LAYERSET3ACTIVELAYER.7", "UNKNOWN" );
    AddProp( aProps, "LAYERSET3ISCURRENT", "FALSE" );
    AddProp( aProps, "LAYERSET3ISLOCKED", "TRUE" );
    AddProp( aProps, "LAYERSET3FLIPBOARD", "FALSE" );

    AddProp( aProps, "LAYERSET4NAME", "&NonSignal Layers" );
    AddProp( aProps, "LAYERSET4LAYERS",
             "MultiLayer,TopPaste,TopOverlay,TopSolder,BottomSolder,BottomOverlay,"
             "BottomPaste,DrillGuide,KeepOutLayer,DrillDrawing" );
    AddProp( aProps, "LAYERSET4ACTIVELAYER.7", "MULTILAYER" );
    AddProp( aProps, "LAYERSET4ISCURRENT", "FALSE" );
    AddProp( aProps, "LAYERSET4ISLOCKED", "TRUE" );
    AddProp( aProps, "LAYERSET4FLIPBOARD", "FALSE" );

    AddProp( aProps, "LAYERSET5NAME", "&Mechanical Layers" );
    AddProp( aProps, "LAYERSET5LAYERS", mechTokens );
    AddProp( aProps, "LAYERSET5ACTIVELAYER.7", "MECHANICAL1" );
    AddProp( aProps, "LAYERSET5ISCURRENT", "FALSE" );
    AddProp( aProps, "LAYERSET5ISLOCKED", "TRUE" );
    AddProp( aProps, "LAYERSET5FLIPBOARD", "FALSE" );
}

// Arc helper: points are in Altium coordinate space (mils, Y up) ------------
struct ARC_ALT
{
    bool   valid = false;
    double cx = 0.0;
    double cy = 0.0;
    double radius = 0.0;
    double startAngle = 0.0;
    double endAngle = 0.0;
};

double ccwSpan( double aFrom, double aTo )
{
    double s = std::fmod( aTo - aFrom, 360.0 );
    if( s < 0.0 )
        s += 360.0;
    return s;
}

ARC_ALT ArcFrom3Points( double x1, double y1, double x2, double y2, double x3, double y3 )
{
    ARC_ALT out;
    double d = 2.0 * ( x1 * ( y2 - y3 ) + x2 * ( y3 - y1 ) + x3 * ( y1 - y2 ) );

    if( std::abs( d ) < 1e-12 )
        return out;

    double ux = ( ( x1 * x1 + y1 * y1 ) * ( y2 - y3 )
                + ( x2 * x2 + y2 * y2 ) * ( y3 - y1 )
                + ( x3 * x3 + y3 * y3 ) * ( y1 - y2 ) ) / d;
    double uy = ( ( x1 * x1 + y1 * y1 ) * ( x3 - x2 )
                + ( x2 * x2 + y2 * y2 ) * ( x1 - x3 )
                + ( x3 * x3 + y3 * y3 ) * ( x2 - x1 ) ) / d;

    double a0 = std::atan2( y1 - uy, x1 - ux ) * 180.0 / M_PI;
    double am = std::atan2( y2 - uy, x2 - ux ) * 180.0 / M_PI;
    double a1 = std::atan2( y3 - uy, x3 - ux ) * 180.0 / M_PI;

    double span = ccwSpan( a0, a1 );
    double spanMid = ccwSpan( a0, am );

    if( spanMid <= span )
    {
        out.startAngle = a0;
        out.endAngle = a0 + span;
    }
    else
    {
        double span2 = ccwSpan( a1, a0 );
        out.startAngle = a1;
        out.endAngle = a1 + span2;
    }

    out.cx = ux;
    out.cy = uy;
    out.radius = std::hypot( x1 - ux, y1 - uy );
    out.valid = true;
    return out;
}

// Record builders -------------------------------------------------------------
BUF MakeTrackRecord( PCB_LAYER_ID aLayer, int aNet, int aComponent, int aX1, int aY1, int aX2,
                     int aY2, int aWidth )
{
    LAYER_MAP lm = MapLayer( aLayer );

    BUF rec;
    rec.U8( 0x04 ); // ALTIUM_RECORD::TRACK
    rec.U32( 49 );  // subrecord length

    rec.U8( static_cast<uint8_t>( lm.id6 ) );
    rec.U8( 0x0C );
    rec.U8( 0x00 );
    rec.U16( static_cast<uint16_t>( aNet ) );
    rec.U16( 0xFFFF );
    rec.U16( static_cast<uint16_t>( aComponent ) );
    rec.U32( 0xFFFFFFFF );
    rec.I32( ToRaw( aX1 ) );
    rec.I32( -ToRaw( aY1 ) );
    rec.I32( ToRaw( aX2 ) );
    rec.I32( -ToRaw( aY2 ) );
    rec.I32( std::max<int32_t>( 1, ToRaw( aWidth ) ) );
    rec.U16( 0 );   // subpolyindex
    rec.U8( 0 );    // pad
    rec.U32( 0 );   // unionindex
    rec.U8( 0 );    // pad
    rec.U32( lm.id7 );
    if( !g_legacyV5 )
    {
        rec.U8( 0 );    // keepout restrictions
        rec.U8( 0 );
        rec.U8( 0 );
        rec.U8( 0 );
    }

    // PCB 5.0 binary stores the 45-byte record without the trailing 4 bytes.
    if( g_legacyV5 )
        rec.data[1] = 45;

    return rec;
}

BUF MakeArcRecord( PCB_LAYER_ID aLayer, int aNet, int aComponent, double aCxMM, double aCyMM,
                   double aRadiusMM, double aStartAngle, double aEndAngle, int aWidth )
{
    LAYER_MAP lm = MapLayer( aLayer );

    BUF rec;
    rec.U8( 0x01 ); // ALTIUM_RECORD::ARC
    rec.U32( 60 );

    rec.U8( static_cast<uint8_t>( lm.id6 ) );
    rec.U8( 0x0C );
    rec.U8( 0x00 );
    rec.U16( static_cast<uint16_t>( aNet ) );
    rec.U16( 0xFFFF );
    rec.U16( static_cast<uint16_t>( aComponent ) );
    rec.U32( 0xFFFFFFFF );

    rec.I32( ToRawMM( aCxMM ) );
    rec.I32( -ToRawMM( aCyMM ) ); // Altium Y up
    rec.I32( ToRawMM( aRadiusMM ) );
    rec.F64( aStartAngle );
    rec.F64( aEndAngle );
    rec.I32( std::max<int32_t>( 1, ToRaw( aWidth ) ) );
    rec.U16( 0 ); // subpolyindex
    rec.U8( 0 );  // padding before unionindex
    rec.U32( 0 ); // unionindex
    rec.U32( lm.id7 );
    if( !g_legacyV5 )
    {
        rec.U8( 0 );
        rec.U8( 0 );
        rec.U8( 0 );
        rec.U8( 0 );
    }

    if( g_legacyV5 )
        rec.data[1] = 56;

    return rec;
}

BUF MakeViaRecord( PCB_LAYER_ID aStartLayer, PCB_LAYER_ID aEndLayer, int aNet, int aX, int aY,
                   int aDiameter, int aHole )
{
    LAYER_MAP ls = MapLayer( aStartLayer );
    LAYER_MAP le = MapLayer( aEndLayer );

    BUF rec;
    rec.U8( 0x03 ); // ALTIUM_RECORD::VIA
    rec.U32( 74 );  // subrecord length (simple via format <= 74)

    rec.U8( 0 );
    rec.U8( 0x0C );
    rec.U8( 0x00 );
    rec.U16( static_cast<uint16_t>( aNet ) );
    rec.U16( 0xFFFF );
    rec.U16( 0xFFFF );
    rec.U32( 0xFFFFFFFF );
    rec.I32( ToRaw( aX ) );
    rec.I32( -ToRaw( aY ) );
    rec.I32( ToRaw( aDiameter ) );
    rec.I32( ToRaw( aHole ) );
    rec.U8( static_cast<uint8_t>( ls.id6 ) );
    rec.U8( static_cast<uint8_t>( le.id6 ) );

    if( g_legacyV5 )
    {
        // PCB 5.0 binary uses the full 299-byte via record.
        rec.data.clear();
        rec.U8( 0x03 );
        rec.U32( 299 );
        rec.U8( 0x4A );
        rec.U8( 0x0C );
        rec.U8( 0x00 );
        rec.U16( static_cast<uint16_t>( aNet ) );
        rec.U16( 0xFFFF );
        rec.U16( 0xFFFF );
        rec.U32( 0xFFFFFFFF );
        rec.I32( ToRaw( aX ) );
        rec.I32( -ToRaw( aY ) );
        rec.I32( ToRaw( aDiameter ) );
        rec.I32( ToRaw( aHole ) );
        rec.U8( static_cast<uint8_t>( ls.id6 ) );
        rec.U8( static_cast<uint8_t>( le.id6 ) );
        rec.U8( 0 ); // offset 31

        rec.I32( 100000 ); // thermal relief air gap
        rec.U8( 4 );       // conductor count
        rec.U8( 0 );
        rec.I32( 100000 ); // conductor width
        rec.I32( 200000 );
        rec.I32( 200000 );
        for( int ii = 0; ii < 4; ++ii )
            rec.U8( 0 );
        rec.I32( 40000 ); // solder mask expansion front 4 mil
        for( int ii = 0; ii < 8; ++ii )
            rec.U8( 0 );
        rec.U8( 0 );
        rec.U8( 0 );
        for( int ii = 0; ii < 6; ++ii )
            rec.U8( 0 );
        rec.U8( 0 ); // via mode SIMPLE

        for( int ii = 0; ii < 32; ++ii )
            rec.I32( ToRaw( aDiameter ) );

        // 38 bytes skippable area, with V7 layer id kept at its traditional slot.
        for( int ii = 0; ii < 38; ++ii )
            rec.U8( 0 );
        const size_t v7Pos = 5 + 203;
        rec.data[v7Pos + 0] = 0x0F;
        rec.data[v7Pos + 1] = 0x00;
        rec.data[v7Pos + 2] = 0x03;
        rec.data[v7Pos + 3] = 0x01;

        rec.U8( 0 );       // separate bottom expansion
        rec.I32( 40000 );  // solder mask expansion back
        for( int ii = 0; ii < 53; ++ii )
            rec.U8( 0 );

        return rec;
    }

    while( rec.data.size() < 5 + 74 )
        rec.U8( 0 );

    return rec;
}

BUF MakePadRecord( const PAD* aPad, int aNet, int aComponent )
{
    PAD_ATTRIB attrib = aPad->GetAttribute();
    bool       through = attrib == PAD_ATTRIB::PTH || attrib == PAD_ATTRIB::NPTH;

    PCB_LAYER_ID copperLayer = F_Cu;
    if( aPad->IsOnLayer( B_Cu ) && !aPad->IsOnLayer( F_Cu ) )
        copperLayer = B_Cu;

    LAYER_MAP    lm;
    if( through )
        lm = { 74, 0, "MULTILAYER" };
    else
        lm = MapLayer( copperLayer );

    VECTOR2I size = aPad->GetSize( F_Cu );
    VECTOR2I drill = aPad->GetDrillSize();
    int      hole = std::min( drill.x, drill.y );
    if( hole < 0 )
        hole = 0;

    bool plated = hole > 0 && attrib != PAD_ATTRIB::NPTH;

    double ratio = 0.0;
    uint8_t altShape = 0;
    PAD_SHAPE shape = aPad->GetShape( F_Cu );
    uint8_t padShape = 2; // RECT

    switch( shape )
    {
    case PAD_SHAPE::CIRCLE:
    case PAD_SHAPE::OVAL:
        padShape = 1;
        break;
    case PAD_SHAPE::RECTANGLE:
    case PAD_SHAPE::TRAPEZOID:
    case PAD_SHAPE::CUSTOM:
        padShape = 2;
        break;
    case PAD_SHAPE::ROUNDRECT:
        padShape = 1;
        altShape = 9;
        ratio = aPad->GetRoundRectRadiusRatio( F_Cu );
        break;
    case PAD_SHAPE::CHAMFERED_RECT:
        padShape = 3;
        break;
    default:
        padShape = 2;
        break;
    }

    std::string padNum = Utf8( aPad->GetNumber() );
    BUF rec;
    rec.U8( 0x02 ); // ALTIUM_RECORD::PAD

    // Subrecord 1: pad designator
    {
        BUF sub;
        sub.Str8( padNum );
        rec.U32( static_cast<uint32_t>( sub.data.size() ) );
        rec.Append( sub );
    }

    // Subrecord 2: unknown, always 1 zero byte
    rec.U32( 1 );
    rec.U8( 0 );

    // Subrecord 3: constant 5 bytes in Altium's records
    rec.U32( 5 );
    rec.U8( 0x04 );
    rec.U8( 0x7C );
    rec.U8( 0x26 );
    rec.U8( 0x7C );
    rec.U8( 0x30 );

    // Subrecord 4
    rec.U32( 1 );
    rec.U8( 0 );

    // Subrecord 5: 118 bytes
    {
        BUF sub;
        sub.U8( static_cast<uint8_t>( lm.id6 ) );
        sub.U8( 0x0C );
        sub.U8( 0x00 );
        sub.U16( static_cast<uint16_t>( aNet ) );
        sub.U16( 0xFFFF );
        sub.U16( static_cast<uint16_t>( aComponent ) );
        sub.U32( 0xFFFFFFFF );
        sub.I32( ToRaw( aPad->GetPosition().x ) );
        sub.I32( -ToRaw( aPad->GetPosition().y ) );

        auto putSize = [&]( const VECTOR2I& aSize )
        {
            sub.I32( ToRaw( aSize.x ) );
            sub.I32( ToRaw( aSize.y ) );
        };

        putSize( size );
        putSize( size );
        putSize( size );
        sub.I32( ToRaw( hole ) );
        sub.U8( padShape );
        sub.U8( padShape );
        sub.U8( padShape );
        sub.F64( aPad->GetOrientationDegrees() );
        sub.U8( plated ? 1 : 0 );
        sub.U8( 0 );
        sub.U8( 0 ); // pad mode SIMPLE
        for( int ii = 0; ii < 23; ++ii )
            sub.U8( 0 );

        auto pasteMargin = aPad->GetLocalSolderPasteMargin();
        auto solderMargin = aPad->GetLocalSolderMaskMargin();
        sub.I32( pasteMargin.has_value() ? ToRaw( *pasteMargin ) : 0 );   // paste mask manual
        sub.I32( solderMargin.has_value() ? ToRaw( *solderMargin ) : 0 ); // solder mask manual
        for( int ii = 0; ii < 7; ++ii )
            sub.U8( 0 );
        sub.U8( pasteMargin.has_value() ? 2 : 1 );   // paste mask mode (2 = MANUAL)
        sub.U8( solderMargin.has_value() ? 2 : 1 );  // solder mask mode (2 = MANUAL)
        for( int ii = 0; ii < 3; ++ii )
            sub.U8( 0 );
        sub.F64( 0.0 ); // hole rotation (offset 106..113)
        // Offset 114: V7 saved layer id (Altium's modern layer identity).
        uint32_t padLayerV7 = through ? 0x0103000Fu : lm.id7;
        sub.U32( padLayerV7 );

        if( g_legacyV5 )
        {
            // PCB 5.0 binary pads carry a 52-byte padstack/UID tail, making
            // subrecord 5 170 bytes long.
            sub.U8( 0 );
            sub.U8( 0 );
            sub.U8( 0 );
            sub.I32( solderMargin.has_value() ? ToRaw( *solderMargin ) : 0 );
            sub.U8( 0 );
            for( int ii = 0; ii < 32; ++ii )
                sub.U8( 0 ); // two GUIDs in Altium's files; zero is accepted
            for( int ii = 0; ii < 4; ++ii )
                sub.U8( 0 );
            sub.I32( 0x7FFFFFFF );
            sub.I32( 0x7FFFFFFF );
        }

        rec.U32( static_cast<uint32_t>( sub.data.size() ) );
        rec.Append( sub );
    }

    // Subrecord 6: rounded rectangles need the per-layer geometry plus the
    // full-stack table that Altium saves for authored rounded rectangles.
    if( altShape == 9 )
    {
        BUF sub;
        const int rawW = ToRaw( size.x );
        const int rawH = ToRaw( size.y );
        for( int ii = 0; ii < 29; ++ii )
            sub.I32( rawW );
        for( int ii = 0; ii < 29; ++ii )
            sub.I32( rawH );
        for( int ii = 0; ii < 29; ++ii )
            sub.U8( padShape );
        sub.U8( 0 ); // skip
        sub.U8( 0 ); // hole shape round
        sub.I32( 0 ); // slot size
        sub.F64( 0.0 ); // slot rotation
        for( int ii = 0; ii < 32; ++ii )
            sub.I32( 0 ); // hole offset x
        for( int ii = 0; ii < 32; ++ii )
            sub.I32( 0 ); // hole offset y
        sub.U8( 0 );
        uint8_t corner = static_cast<uint8_t>(
                std::clamp( std::lround( ratio * 200.0 ), 0L, 100L ) );
        for( int ii = 0; ii < 32; ++ii )
            sub.U8( altShape );
        for( int ii = 0; ii < 32; ++ii )
            sub.U8( corner );

        // Removed-copper-layer map (32 bytes) + full-stack layer table (15-byte entries).
        for( int ii = 0; ii < 32; ++ii )
            sub.U8( 0 );
        sub.U32( 1 ); // one full-stack entry
        sub.U32( 15 ); // entry stride
        sub.U16( 4 ); // base layer code
        sub.U16( 0x0180 ); // mode flags
        sub.U8( altShape );
        sub.I32( rawW );
        sub.I32( rawH );
        sub.U16( corner );

        rec.U32( static_cast<uint32_t>( sub.data.size() ) );
        rec.Append( sub );
    }
    else
    {
        rec.U32( 0 );
    }

    return rec;
}

BUF MakeTextRecord( const wxString& aText, int aPosX, int aPosY, int aHeight, int aWidth,
                    double aRotation, PCB_LAYER_ID aLayer, int aComponent, bool aIsDesignator,
                    bool aIsComment, bool aMirrored, bool aBold, bool aItalic )
{
    LAYER_MAP lm = MapLayer( aLayer );
    std::string txt = Utf8( aText );

    BUF rec;
    rec.U8( 0x05 ); // ALTIUM_RECORD::TEXT
    rec.U32( 252 );

    BUF sub;
    sub.U8( static_cast<uint8_t>( lm.id6 ) );
    sub.U8( 0x0C );
    sub.U8( 0x00 );
    sub.U8( 0xFF );
    sub.U8( 0xFF );
    sub.U8( 0xFF );
    sub.U8( 0xFF );
    sub.U16( static_cast<uint16_t>( aComponent ) );
    sub.U32( 0xFFFFFFFF );
    sub.I32( ToRaw( aPosX ) );
    sub.I32( -ToRaw( aPosY ) );
    sub.I32( ToRaw( aHeight ) );
    sub.U16( 1 ); // stroke font type
    sub.F64( aRotation );
    sub.U8( aMirrored ? 1 : 0 );
    sub.I32( std::max<int32_t>( 1, ToRaw( aWidth ) ) );
    sub.U8( aIsComment ? 1 : 0 );
    sub.U8( aIsDesignator ? 1 : 0 );
    sub.U8( 0 );
    sub.U8( 0 ); // STROKE font type
    sub.U8( aBold ? 1 : 0 );
    sub.U8( aItalic ? 1 : 0 );

    // 64-byte UTF-16 font name buffer
    {
        std::string fname = "Arial";
        for( size_t ii = 0; ii < 64; ++ii )
        {
            if( ii < fname.size() * 2 )
                sub.U8( static_cast<uint8_t>( fname[ii / 2] ) );
            else
                sub.U8( 0 );
        }
    }

    sub.U8( 0 );       // isInverted
    sub.I32( 0 );      // margin border width
    sub.U32( 0xFFFFFFFF ); // widestring index (not using wide string table)
    sub.U32( 0 );
    sub.U8( 0 );       // isInvertedRect
    sub.I32( 0 );      // textbox width
    sub.I32( 0 );      // textbox height
    sub.U8( 0 );       // textbox justification
    sub.I32( 0 );      // text offset width
    // The 93-byte barcode block ends with the V7 layer id at offset 226.
    for( int ii = 0; ii < 89; ++ii )
        sub.U8( 0 );
    sub.U32( lm.id7 );
    sub.U8( 0 ); // isFrame
    sub.U8( 0 ); // isOffsetBorder
    for( int ii = 0; ii < 8; ++ii )
        sub.U8( 0 );
    sub.U8( 0 ); // justification valid
    for( int ii = 0; ii < 11; ++ii )
        sub.U8( 0 );

    const size_t textSubLen = g_legacyV5 ? 232 : 252;
    while( sub.data.size() < textSubLen )
        sub.U8( 0 );
    if( sub.data.size() > textSubLen )
        sub.data.resize( textSubLen );

    rec.data.clear();
    rec.U8( 0x05 );
    rec.U32( static_cast<uint32_t>( textSubLen ) );
    rec.Append( sub );

    // Subrecord 2: text string (length-prefixed byte string)
    {
        BUF s;
        s.Str8( txt );
        rec.U32( static_cast<uint32_t>( s.data.size() ) );
        rec.Append( s );
    }

    return rec;
}

BUF MakeExtendedRegionRecord( PCB_LAYER_ID aLayer, int aNet, int aComponent,
                              const SHAPE_LINE_CHAIN& aOutline,
                              const std::vector<SHAPE_LINE_CHAIN>& aHoles )
{
    LAYER_MAP lm = MapLayer( aLayer );

    PROPS props;
    AddProp( props, "V7_LAYER", LayerPropName( aLayer ) );
    AddProp( props, "NAME", "" );
    AddProp( props, "KIND", "0" );
    AddProp( props, "SUBPOLYINDEX", "-1" );
    AddProp( props, "UNIONINDEX", "0" );
    AddProp( props, "ARCRESOLUTION", "0.5mil" );
    AddProp( props, "ISSHAPEBASED", "FALSE" );
    AddProp( props, "CAVITYHEIGHT", "0mil" );
    AddProp( props, "ISBOARDCUTOUT", "FALSE" );
    AddProp( props, "KEEPOUTRESTRICTIONS", "0" );

    BUF body;
    body.U8( static_cast<uint8_t>( lm.id6 ) );
    body.U8( 0x0C );
    body.U8( 0x00 );
    body.U16( static_cast<uint16_t>( aNet ) );
    body.U16( 0xFFFF ); // polygon
    body.U16( static_cast<uint16_t>( aComponent ) );
    body.U8( 0xFF );
    body.U8( 0xFF );
    body.U8( 0xFF );
    body.U8( 0xFF );
    body.U8( 0x00 );
    body.U16( static_cast<uint16_t>( aHoles.size() ) );
    body.U16( 0 );

    std::vector<uint8_t> propRec = MakePropRecord( props );
    body.Bytes( propRec.data(), propRec.size() );

    int n = aOutline.PointCount();
    // The importer adds one closing vertex when reading extended regions, so
    // store N and emit N+1 vertices with the first point repeated.
    body.U32( static_cast<uint32_t>( n ) );

    auto putVertex = [&]( const VECTOR2I& aPt )
    {
        body.U8( 0 );
        body.I32( ToRaw( aPt.x ) );
        body.I32( -ToRaw( aPt.y ) );
        body.I32( 0 );
        body.I32( 0 );
        body.I32( 0 );
        body.F64( 0.0 );
        body.F64( 0.0 );
    };

    for( int ii = 0; ii < n; ++ii )
        putVertex( aOutline.CPoint( ii ) );

    if( n > 0 )
        putVertex( aOutline.CPoint( 0 ) );

    for( const SHAPE_LINE_CHAIN& hole : aHoles )
    {
        int hn = hole.PointCount();
        body.U32( static_cast<uint32_t>( hn ) );
        for( int ii = 0; ii < hn; ++ii )
        {
            const VECTOR2I& pt = hole.CPoint( ii );
            body.F64( static_cast<double>( ToRaw( pt.x ) ) );
            body.F64( static_cast<double>( -ToRaw( pt.y ) ) );
        }
    }

    BUF rec;
    rec.U8( 0x0B ); // ALTIUM_RECORD::REGION
    rec.U32( static_cast<uint32_t>( body.data.size() ) );
    rec.Append( body );
    return rec;
}

struct ALT_MODEL_DEF
{
    std::string          name;
    std::string          guid;
    uint32_t             checksum = 0;
    double               rotX = 0.0;
    double               rotY = 0.0;
    double               rotZ = 0.0;
    double               dzMils = 0.0;
    std::vector<uint8_t> compressed;
};

struct ALT_BODY_INSTANCE
{
    int                                       component = 0;
    bool                                      bottom = false;
    int                                       modelDefIndex = 0;
    double                                    model2dX = 0.0;
    double                                    model2dY = 0.0;
    double                                    rotX = 0.0;
    double                                    rotY = 0.0;
    double                                    rotZTotal = 0.0;
    double                                    dzMils = 0.0;
    std::vector<std::pair<double, double>>    outline;
};

bool ReadFileBytes( const wxString& aPath, std::vector<uint8_t>& aOut )
{
    wxFile file;

    if( !file.Open( aPath, wxFile::read ) )
        return false;

    wxFileOffset len = file.Length();

    if( len < 0 )
        return false;

    aOut.resize( static_cast<size_t>( len ) );

    if( len > 0 )
    {
        ssize_t read = file.Read( aOut.data(), aOut.size() );
        if( read != static_cast<ssize_t>( len ) )
            return false;
    }

    return true;
}

bool ResolveModelData( BOARD* aBoard, const FOOTPRINT* aFp, const wxString& aModelPath,
                       std::string& aName, std::vector<uint8_t>& aData )
{
    wxString path = aModelPath;
    path.Trim( true ).Trim( false );

    if( path.IsEmpty() )
        return false;

    const wxString embedPrefix = wxS( "kicad-embed://" );

    if( path.StartsWith( embedPrefix ) )
    {
        wxString embName = path.Mid( embedPrefix.length() );
        aName = Utf8( embName );

        const EMBEDDED_FILES* sources[] = { aFp->GetEmbeddedFiles(), aBoard->GetEmbeddedFiles() };

        for( const EMBEDDED_FILES* source : sources )
        {
            if( !source )
                continue;

            EMBEDDED_FILES::EMBEDDED_FILE* ef = source->GetEmbeddedFile( embName );

            if( ef && !ef->decompressedData.empty() )
            {
                aData.assign( reinterpret_cast<const uint8_t*>( ef->decompressedData.data() ),
                              reinterpret_cast<const uint8_t*>( ef->decompressedData.data() )
                                      + ef->decompressedData.size() );
                return true;
            }
        }

        return false;
    }

    wxString basePath = wxFileName( aBoard->GetFileName() ).GetPath();
    wxString resolved;
    std::vector<const EMBEDDED_FILES*> stack;

    if( aFp->GetEmbeddedFiles() )
        stack.push_back( aFp->GetEmbeddedFiles() );
    if( aBoard->GetEmbeddedFiles() )
        stack.push_back( aBoard->GetEmbeddedFiles() );

    PROJECT* project = aBoard->GetProject();
    FILENAME_RESOLVER* resolver = project ? PROJECT_PCB::Get3DFilenameResolver( project ) : nullptr;

    if( resolver )
        resolved = resolver->ResolvePath( path, basePath, stack );

    if( resolved.IsEmpty() || !wxFileName::FileExists( resolved ) )
    {
        wxString expanded = ExpandEnvVarSubstitutions( path, project );

        if( !expanded.IsEmpty() && wxFileName::FileExists( expanded ) )
            resolved = expanded;
        else if( wxFileName::FileExists( path ) )
            resolved = path;
        else if( !basePath.IsEmpty() )
        {
            wxFileName rel( basePath, path );
            if( rel.FileExists() )
                resolved = rel.GetFullPath();
        }
    }

    if( resolved.IsEmpty() || !wxFileName::FileExists( resolved ) )
        return false;

    aName = Utf8( wxFileName( resolved ).GetFullName() );

    if( aName.empty() )
        aName = Utf8( path.AfterLast( '/' ).AfterLast( '\\' ) );

    return ReadFileBytes( resolved, aData );
}

uint32_t ComputeAltiumChecksum( const std::vector<uint8_t>& aData )
{
    uint64_t checksum = 0;
    uint64_t weightState = 1;

    for( uint8_t byte : aData )
    {
        uint64_t weight = ( weightState == 1 ) ? 1 : ( weightState - 1 );
        checksum = ( checksum + static_cast<uint64_t>( byte ) * weight ) & 0xFFFFFFFFULL;
        ++weightState;
    }

    return static_cast<uint32_t>( checksum );
}

bool ZlibCompressData( const std::vector<uint8_t>& aIn, std::vector<uint8_t>& aOut )
{
    uLongf destLen = compressBound( static_cast<uLong>( aIn.size() ) );
    aOut.resize( static_cast<size_t>( destLen ) );

    int rc = compress2( aOut.data(), &destLen,
                        aIn.empty() ? nullptr : aIn.data(),
                        static_cast<uLong>( aIn.size() ), Z_DEFAULT_COMPRESSION );

    if( rc != Z_OK )
        return false;

    aOut.resize( static_cast<size_t>( destLen ) );
    return true;
}

std::string FormatDistanceValue( double aVal )
{
    if( std::fabs( aVal - std::round( aVal ) ) < 1e-9 )
        return std::to_string( static_cast<long long>( std::llround( aVal ) ) );

    return FormatFixedValue( aVal, 3 );
}

std::string FormatMilValue( double aMils )
{
    return FormatFixedValue( aMils, 4 ) + "mil";
}

std::vector<uint8_t> MakeModelRecord( const ALT_MODEL_DEF& aDef )
{
    int32_t signedChecksum = static_cast<int32_t>( aDef.checksum );

    std::string props;
    props += "EMBED=TRUE";
    props += "|MODELSOURCE=Undefined";
    props += "|ID=" + aDef.guid;
    props += "|ROTX=" + FormatFixedValue( aDef.rotX, 3 );
    props += "|ROTY=" + FormatFixedValue( aDef.rotY, 3 );
    props += "|ROTZ=" + FormatFixedValue( aDef.rotZ, 3 );
    props += "|DZ=" + FormatDistanceValue( aDef.dzMils );
    props += "|CHECKSUM=" + std::to_string( signedChecksum );
    props += "|NAME=" + aDef.name;
    props.push_back( '\0' );

    BUF rec;
    rec.U32( static_cast<uint32_t>( props.size() ) );
    rec.Bytes( props.data(), props.size() );
    return rec.data;
}

std::vector<uint8_t> MakeComponentBodyRecord( const ALT_MODEL_DEF& aDef,
                                              const ALT_BODY_INSTANCE& aInst,
                                              bool aShapeBased )
{
    std::string identifier;

    for( unsigned char c : aDef.name )
    {
        if( !identifier.empty() )
            identifier += ",";
        identifier += std::to_string( static_cast<int>( c ) );
    }

    std::string props;
    auto add = [&]( const std::string& aKey, const std::string& aVal )
    {
        if( !props.empty() )
            props.push_back( '|' );
        props += aKey;
        props.push_back( '=' );
        props += aVal;
    };

    add( "KIND", "0" );
    add( "ISBOARDCUTOUT", "FALSE" );
    add( "ISSHAPEBASED", "FALSE" );
    add( "SUBPOLYINDEX", "-1" );
    add( "UNIONINDEX", "0" );
    add( "STANDOFFHEIGHT", "0.0000mil" );
    add( "OVERALLHEIGHT", FormatMil4( pcbIUScale.mmToIU( 1.0 ) ) );
    add( "CAVITYHEIGHT", "0.0000mil" );
    add( "BODYPROJECTION", aInst.bottom ? "1" : "0" );
    add( "BODYCOLOR3D", "8421504" );
    add( "BODYOPACITY3D", "1.0" );
    add( "IDENTIFIER", identifier );
    add( "TEXTURE", "" );
    add( "TEXTURECENTERX", "0.0000mil" );
    add( "TEXTURECENTERY", "0.0000mil" );
    add( "TEXTURESIZEX", "0.0000mil" );
    add( "TEXTURESIZEY", "0.0000mil" );
    add( "TEXTUREROTATION", " 0.00000000000000E+0000" );
    add( "ARCRESOLUTION", "0.5000mil" );
    add( "V7_LAYER", aInst.bottom ? "MECHANICAL14" : "MECHANICAL13" );
    add( "NAME", g_legacyV5 ? std::string() : aDef.name );
    add( "MODELID", aDef.guid );
    add( "MODEL.CHECKSUM", std::to_string( static_cast<uint32_t>( aDef.checksum ) ) );
    add( "MODEL.EMBED", g_legacyV5 ? "FALSE" : "TRUE" );
    add( "MODEL.NAME", g_legacyV5 ? std::string() : aDef.name );
    add( "MODEL.2D.X", FormatMilValue( aInst.model2dX ) );
    add( "MODEL.2D.Y", FormatMilValue( aInst.model2dY ) );
    add( "MODEL.2D.ROTATION", "0.000" );
    add( "MODEL.3D.ROTX", FormatFixedValue( aInst.rotX, 3 ) );
    add( "MODEL.3D.ROTY", FormatFixedValue( aInst.rotY, 3 ) );
    add( "MODEL.3D.ROTZ", FormatFixedValue( aInst.rotZTotal, 3 ) );
    add( "MODEL.3D.DZ", FormatMilValue( aInst.dzMils ) );
    add( "MODEL.MODELTYPE", g_legacyV5 ? "0" : "1" );
    add( "MODEL.MODELSOURCE", "Undefined" );
    if( g_legacyV5 )
    {
        add( "MODEL.EXTRUDED.MINZ", "0.0000mil" );
        add( "MODEL.EXTRUDED.MAXZ", FormatMil4( pcbIUScale.mmToIU( 1.0 ) ) );
    }
    props.push_back( '\0' );

    BUF sub;
    sub.U8( aInst.bottom ? 70 : 69 ); // Mechanical 14 / Mechanical 13
    sub.U8( 0x04 ); // flags1: not locked, not polygon outline
    sub.U8( 0x00 ); // flags2
    sub.U16( 0xFFFF ); // net
    sub.U16( 0xFFFF ); // polygon
    sub.U16( static_cast<uint16_t>( aInst.component ) );
    for( int ii = 0; ii < 5; ++ii )
        sub.U8( 0 );
    sub.U16( 0 ); // holes
    for( int ii = 0; ii < 2; ++ii )
        sub.U8( 0 );
    sub.U32( static_cast<uint32_t>( props.size() ) );
    sub.Bytes( props.data(), props.size() );

    if( !aShapeBased )
    {
        sub.U32( static_cast<uint32_t>( aInst.outline.size() ) );
        for( const auto& [x, y] : aInst.outline )
        {
            sub.F64( x );
            sub.F64( y );
        }
    }
    else
    {
        int n = static_cast<int>( aInst.outline.size() );
        sub.U32( static_cast<uint32_t>( n ) );
        for( int ii = 0; ii <= n; ++ii )
        {
            const auto& pt = aInst.outline[ii % n];
            int32_t x = static_cast<int32_t>( std::llround( pt.first ) );
            int32_t y = static_cast<int32_t>( std::llround( pt.second ) );
            sub.U8( 0 ); // line vertex
            sub.I32( x );
            sub.I32( y );
            sub.I32( x ); // arc center x
            sub.I32( y ); // arc center y
            sub.I32( 0 ); // radius
            sub.F64( 0.0 );
            sub.F64( 0.0 );
        }
    }

    BUF rec;
    rec.U8( 0x0C ); // ALTIUM_RECORD::COMPONENT_BODY
    rec.U32( static_cast<uint32_t>( sub.data.size() ) );
    rec.Append( sub );
    return rec.data;
}

class STREAM_BUNDLE
{
public:
    void Add( const BUF& aRecord )
    {
        m_data.insert( m_data.end(), aRecord.data.begin(), aRecord.data.end() );
        m_count++;
    }

    void WriteTo( ALTIUM_CFB_WRITER& aWriter, const std::string& aName ) const
    {
        BUF hdr;
        hdr.U32( m_count );
        aWriter.AddStream( aName + "/Header", hdr.data );
        aWriter.AddStream( aName + "/Data", m_data );
    }

    uint32_t count() const { return m_count; }

private:
    std::vector<uint8_t> m_data;
    uint32_t             m_count = 0;
};

} // namespace

namespace ALTIUM
{

bool ExportPcbDocAscii( BOARD* aBoard, const wxString& aPath, wxString* aError );

bool ExportPcbDoc( BOARD* aBoard, const wxString& aPath, wxString* aError,
                   ALTIUM_PCB_FORMAT aFormat )
{
    if( !aBoard )
    {
        if( aError )
            *aError = "No board to export";
        return false;
    }

    g_legacyV5 = ( aFormat == ALTIUM_PCB_FORMAT::BINARY_5 );
    BuildLayerTable( aBoard );

    struct LAYER_TABLE_GUARD
    {
        ~LAYER_TABLE_GUARD()
        {
            g_legacyV5 = false;
            ClearLayerTable();
        }
    } layerTableGuard;

    if( aFormat == ALTIUM_PCB_FORMAT::ASCII )
        return ExportPcbDocAscii( aBoard, aPath, aError );

    // Collect net names and assign Altium net indices.
    std::map<int, wxString> netNamesByCode;

    auto addNetCode = [&]( int aCode )
    {
        if( aCode <= 0 || netNamesByCode.count( aCode ) )
            return;
        const NETINFO_ITEM* ni = aBoard->FindNet( aCode );
        if( ni && !ni->GetNetname().IsEmpty() )
            netNamesByCode[aCode] = ni->GetNetname();
    };

    for( const PCB_TRACK* track : aBoard->Tracks() )
        addNetCode( track->GetNetCode() );
    for( const FOOTPRINT* fp : aBoard->Footprints() )
    {
        for( const PAD* pad : fp->Pads() )
            addNetCode( pad->GetNetCode() );
    }
    for( const ZONE* zone : aBoard->Zones() )
        addNetCode( zone->GetNetCode() );

    std::vector<std::pair<wxString, int>> netList;
    for( const auto& [code, name] : netNamesByCode )
        netList.emplace_back( name, code );
    std::sort( netList.begin(), netList.end(),
               []( const auto& a, const auto& b ) { return a.first < b.first; } );

    std::map<int, int> netIndex;
    for( size_t ii = 0; ii < netList.size(); ++ii )
        netIndex[netList[ii].second] = static_cast<int>( ii );

    auto netOf = [&]( int aCode ) -> int
    {
        auto it = netIndex.find( aCode );
        return it == netIndex.end() ? 0xFFFF : it->second;
    };

    ALTIUM_CFB_WRITER cfb;

    // ---- FileHeader / FileHeaderSix ----------------------------------------
    if( g_legacyV5 )
    {
        // PCB 5.0 binary header: u32(19) + Pascal short string "PCB 5.0 Binary File".
        const uint8_t fh5[] = {
            0x13, 0x00, 0x00, 0x00, 0x13, 'P', 'C', 'B', ' ', '5', '.', '0', ' ', 'B',
            'i', 'n', 'a', 'r', 'y', ' ', 'F', 'i', 'l', 'e'
        };
        cfb.AddStream( "FileHeader", std::vector<uint8_t>( fh5, fh5 + sizeof( fh5 ) ) );
    }
    else
    {
        const uint8_t fh[] = {
            0x13, 0x00, 0x00, 0x00, 0x50, 0x00, 0x43, 0x00, 0x42, 0x00, 0x20, 0x00,
            0x35, 0x00, 0x2E, 0x00, 0x30, 0x00, 0x20, 0x00, 0x42, 0x00, 0x69, 0x00
        };
        cfb.AddStream( "FileHeader", std::vector<uint8_t>( fh, fh + sizeof( fh ) ) );

        const uint8_t fh6[] = {
            0x13, 0x00, 0x00, 0x00, 0x13, 'P', 'C', 'B', ' ', '6', '.', '0', ' ', 'B', 'i',
            'n', 'a', 'r', 'y', ' ', 'F', 'i', 'l', 'e', 0x0A, 0xD7, 0xA3, 0x70, 0x3D, 0x0A,
            0x14, 0x40, 0x26, 0x00, 0x00, 0x00, 0x26, '{', 'A', 'F', 'C', '9', 'B', 'E', '8',
            'F', '-', 'B', '2', '6', '3', '-', '4', 'C', '4', '7', '-', 'B', '6', 'B', 'A',
            '-', 'C', 'A', '5', '7', 'F', 'B', 'F', '2', '9', '3', '3', '8', '}'
        };
        cfb.AddStream( "FileHeaderSix", std::vector<uint8_t>( fh6, fh6 + sizeof( fh6 ) ) );
    }

    // ---- Board6 ------------------------------------------------------------
    BUF board6Data;
    {
        PROPS props;
        AddProp( props, "SELECTION", "FALSE" );
        AddProp( props, "LAYER", "TOP" );
        AddProp( props, "LOCKED", "TRUE" );
        AddProp( props, "POLYGONOUTLINE", "FALSE" );
        AddProp( props, "USERROUTED", "TRUE" );
        AddProp( props, "KEEPOUT", "FALSE" );
        AddProp( props, "UNIONINDEX", "0" );
        AddProp( props, "FILENAME", "empty.$$$" );
        AddProp( props, "KIND", "Protel_Advanced_PCB" );
        AddProp( props, "VERSION", "5.01" );
        AddProp( props, "DATE", "1/1/2026" );
        AddProp( props, "TIME", "12:00:00 PM" );
        AddProp( props, "ORIGINX", "0mil" );
        AddProp( props, "ORIGINY", "0mil" );
        AddProp( props, "SHEETX", "1000mil" );
        AddProp( props, "SHEETY", "1000mil" );
        AddProp( props, "SHEETWIDTH", "10000mil" );
        AddProp( props, "SHEETHEIGHT", "8000mil" );
        AddProp( props, "SHOWSHEET", "FALSE" );
        int copperCount = aBoard->GetCopperLayerCount();
        if( copperCount < 2 )
            copperCount = 2;
        if( copperCount > 32 )
            copperCount = 32;

        AddBoardLayerStackProperties( props, aBoard, copperCount );
        AddLayerCatalogRows( props, aBoard, "LAYER_V8_" );
        AddLayerCatalogRows( props, aBoard, "V9_CACHE_LAYER" );
        AddPhysicalStackProperties( props, aBoard, copperCount );

        // Board outline from Edge.Cuts.
        SHAPE_POLY_SET outlines;
        bool hasOutline = aBoard->GetBoardPolygonOutlines( outlines, false );

        if( hasOutline && outlines.OutlineCount() > 0 )
        {
            const SHAPE_LINE_CHAIN& outline = outlines.COutline( 0 );
            int n = outline.PointCount();

            for( int ii = 0; ii < n; ++ii )
            {
                const VECTOR2I& pt = outline.CPoint( ii );
                std::string si = std::to_string( ii );
                AddProp( props, "VX" + si, FormatMil( pt.x ) );
                AddProp( props, "VY" + si, FormatMil( pt.y, true ) );
                AddProp( props, "KIND" + si, "0" );
                AddProp( props, "R" + si, "0mil" );
                AddProp( props, "SA" + si, "0" );
                AddProp( props, "EA" + si, "0" );
                AddProp( props, "CX" + si, "0mil" );
                AddProp( props, "CY" + si, "0mil" );
            }

            if( n > 0 )
            {
                const VECTOR2I& pt = outline.CPoint( 0 );
                std::string si = std::to_string( n );
                AddProp( props, "VX" + si, FormatMil( pt.x ) );
                AddProp( props, "VY" + si, FormatMil( pt.y, true ) );
                AddProp( props, "KIND" + si, "0" );
                AddProp( props, "R" + si, "0mil" );
                AddProp( props, "SA" + si, "0" );
                AddProp( props, "EA" + si, "0" );
                AddProp( props, "CX" + si, "0mil" );
                AddProp( props, "CY" + si, "0mil" );
            }
        }

        AddProp( props, "UNIQUEID", "KICADEXP" );

        board6Data.Append( BUF{ MakePropRecord( props ) } );

        BUF hdr;
        hdr.U32( 1 );
        cfb.AddStream( SecName( "Board6" ) + "/Header", hdr.data );
        cfb.AddStream( SecName( "Board6" ) + "/Data", board6Data.data );
    }

    // ---- Nets6 -------------------------------------------------------------
    STREAM_BUNDLE nets;
    for( const auto& [name, code] : netList )
    {
        PROPS props;
        AddProp( props, "SELECTION", "FALSE" );
        AddProp( props, "LAYER", "TOP" );
        AddProp( props, "LOCKED", "FALSE" );
        AddProp( props, "POLYGONOUTLINE", "FALSE" );
        AddProp( props, "USERROUTED", "TRUE" );
        AddProp( props, "KEEPOUT", "FALSE" );
        AddProp( props, "UNIONINDEX", "0" );
        AddProp( props, "PRIMITIVELOCK", "FALSE" );
        AddProp( props, "VISIBLE", "TRUE" );
        AddProp( props, "COLOR", "65535" );
        AddProp( props, "LOOPREMOVAL", "TRUE" );
        AddProp( props, "OVERRIDECOLORFORDRAW", "FALSE" );
        AddProp( props, "JUMPERSVISIBLE", "TRUE" );
        AddProp( props, "MANHATTANLENGTH", "0" );
        AddPropW( props, "NAME", name );
        BUF rec;
        rec.Append( BUF{ MakePropRecord( props ) } );
        nets.Add( rec );
    }
    nets.WriteTo( cfb, SecName( "Nets6" ) );

    // ---- Components6 / Pads6 / Tracks6 / Arcs6 / Texts6 --------------------
    STREAM_BUNDLE components, pads, tracks, arcs, texts, regions, bodies, shapeBodies;
    std::vector<ALT_MODEL_DEF>    modelDefs;
    std::vector<ALT_BODY_INSTANCE> bodyInstances;
    std::map<std::string, int>    modelDefIndex;

    auto addTrack = [&]( PCB_LAYER_ID aLayer, int aNet, int aComp, const VECTOR2I& aStart,
                         const VECTOR2I& aEnd, int aWidth )
    {
        if( aWidth <= 0 )
            aWidth = pcbIUScale.mmToIU( 0.05 );
        tracks.Add( MakeTrackRecord( aLayer, aNet, aComp, aStart.x, aStart.y, aEnd.x, aEnd.y,
                                     aWidth ) );
    };

    auto addArcFrom3Pts = [&]( PCB_LAYER_ID aLayer, int aNet, int aComp, const VECTOR2I& aP0,
                               const VECTOR2I& aP1, const VECTOR2I& aP2, int aWidth )
    {
        double x0 = pcbIUScale.IUTomm( aP0.x );
        double y0 = -pcbIUScale.IUTomm( aP0.y );
        double x1 = pcbIUScale.IUTomm( aP1.x );
        double y1 = -pcbIUScale.IUTomm( aP1.y );
        double x2 = pcbIUScale.IUTomm( aP2.x );
        double y2 = -pcbIUScale.IUTomm( aP2.y );

        ARC_ALT arc = ArcFrom3Points( x0, y0, x1, y1, x2, y2 );

        if( !arc.valid )
        {
            addTrack( aLayer, aNet, aComp, aP0, aP2, aWidth );
            return;
        }

        arcs.Add( MakeArcRecord( aLayer, aNet, aComp, arc.cx, -arc.cy, arc.radius, arc.startAngle,
                                 arc.endAngle, aWidth ) );
    };

    auto addCircleArc = [&]( PCB_LAYER_ID aLayer, int aNet, int aComp, const VECTOR2I& aCenter,
                             int aRadius, int aWidth )
    {
        double cx = pcbIUScale.IUTomm( aCenter.x );
        // MakeArcRecord expects KiCad (Y-down) millimetres and applies the
        // Altium Y-up conversion itself.
        double cy = pcbIUScale.IUTomm( aCenter.y );
        double r = pcbIUScale.IUTomm( aRadius );
        arcs.Add( MakeArcRecord( aLayer, aNet, aComp, cx, cy, r, 0.0, 360.0, aWidth ) );
    };

    auto addShape = [&]( const PCB_SHAPE* aShape, int aComp, bool aInFootprint )
    {
        PCB_LAYER_ID layer = aShape->GetLayer();
        int          net = aInFootprint ? 0xFFFF : netOf( aShape->GetNetCode() );
        int          width = aShape->GetWidth();

        if( width <= 0 )
            width = pcbIUScale.mmToIU( 0.05 );

        switch( aShape->GetShape() )
        {
        case SHAPE_T::SEGMENT:
            addTrack( layer, net, aComp, aShape->GetStart(), aShape->GetEnd(), width );
            break;

        case SHAPE_T::RECTANGLE:
        {
            std::vector<VECTOR2I> corners = aShape->GetRectCorners();

            for( size_t ii = 0; ii < corners.size(); ++ii )
                addTrack( layer, net, aComp, corners[ii], corners[( ii + 1 ) % corners.size()],
                          width );
            break;
        }

        case SHAPE_T::ARC:
            addArcFrom3Pts( layer, net, aComp, aShape->GetStart(), aShape->GetArcMid(),
                            aShape->GetEnd(), width );
            break;

        case SHAPE_T::CIRCLE:
            addCircleArc( layer, net, aComp, aShape->GetCenter(), aShape->GetRadius(), width );
            break;

        case SHAPE_T::POLY:
        {
            const SHAPE_POLY_SET& ps = aShape->GetPolyShape();

            if( aShape->GetFillMode() != FILL_T::NO_FILL )
            {
                for( int oi = 0; oi < ps.OutlineCount(); ++oi )
                {
                    std::vector<SHAPE_LINE_CHAIN> holes;
                    for( int hi = 0; hi < ps.HoleCount( oi ); ++hi )
                        holes.push_back( ps.CHole( oi, hi ) );

                    regions.Add( MakeExtendedRegionRecord( layer, net, aComp, ps.COutline( oi ),
                                                           holes ) );
                }
            }
            else
            {
                for( int oi = 0; oi < ps.OutlineCount(); ++oi )
                {
                    const SHAPE_LINE_CHAIN& chain = ps.COutline( oi );
                    int pts = chain.PointCount();
                    for( int ii = 0; ii < pts; ++ii )
                        addTrack( layer, net, aComp, chain.CPoint( ii ),
                                  chain.CPoint( ( ii + 1 ) % pts ), width );
                }
            }
            break;
        }

        case SHAPE_T::BEZIER:
        {
            const std::vector<VECTOR2I>& pts = aShape->GetBezierPoints();
            for( size_t ii = 0; ii + 1 < pts.size(); ++ii )
                addTrack( layer, net, aComp, pts[ii], pts[ii + 1], width );
            break;
        }

        default:
            break;
        }
    };

    auto addText = [&]( const EDA_TEXT* aTextItem, PCB_LAYER_ID aLayer, int aComp, bool aDesignator,
                        bool aComment, const wxString* aTextOverride = nullptr )
    {
        wxString text = aTextOverride ? *aTextOverride : aTextItem->GetText();
        texts.Add( MakeTextRecord( text, aTextItem->GetTextPos().x,
                                   aTextItem->GetTextPos().y, aTextItem->GetTextHeight(),
                                   std::max( 1, aTextItem->GetTextThickness() ),
                                   aTextItem->GetTextAngleDegrees(), aLayer, aComp, aDesignator,
                                   aComment, false, aTextItem->IsBold(), aTextItem->IsItalic() ) );
    };

    // Footprints and their contents.
    int compIndex = 0;

    for( const FOOTPRINT* fp : aBoard->Footprints() )
    {
        int ci = compIndex++;

        PROPS props;
        AddProp( props, "SELECTION", "FALSE" );
        AddProp( props, "LAYER", fp->IsFlipped() ? "BOTTOM" : "TOP" );
        AddProp( props, "LOCKED", fp->IsLocked() ? "TRUE" : "FALSE" );
        AddProp( props, "POLYGONOUTLINE", "FALSE" );
        AddProp( props, "USERROUTED", "TRUE" );
        AddProp( props, "KEEPOUT", "FALSE" );
        AddProp( props, "PRIMITIVELOCK", "TRUE" );
        AddProp( props, "X", FormatMil( fp->GetPosition().x ) );
        AddProp( props, "Y", FormatMil( fp->GetPosition().y, true ) );
        AddPropW( props, "PATTERN", wxString::FromUTF8( fp->GetFPID().GetLibItemName().c_str() ) );
        AddProp( props, "NAMEON", fp->Reference().IsVisible() ? "TRUE" : "FALSE" );
        AddProp( props, "COMMENTON", fp->Value().IsVisible() ? "TRUE" : "FALSE" );
        AddProp( props, "GROUPNUM", "0" );
        AddProp( props, "COUNT", "0" );
        AddProp( props, "ROTATION", FormatDouble( fp->GetOrientationDegrees() ) );
        AddProp( props, "UNIONINDEX", "0" );
        AddProp( props, "SOURCEFOOTPRINTLIBRARY", "KiCad" );
        AddProp( props, "UNIQUEID", "C" + std::to_string( ci + 1 ) );
        AddPropW( props, "SOURCEDESIGNATOR", fp->GetReference() );
        AddProp( props, "JUMPERSVISIBLE", "TRUE" );
        AddPropW( props, "SOURCELIBREFERENCE", wxString::FromUTF8( fp->GetFPID().GetLibItemName().c_str() ) );
        AddProp( props, "SOURCECOMPONENTLIBRARY", "KiCad" );

        components.Add( BUF{ MakePropRecord( props ) } );

        for( const PAD* pad : fp->Pads() )
            pads.Add( MakePadRecord( pad, netOf( pad->GetNetCode() ), ci ) );

        for( const BOARD_ITEM* item : fp->GraphicalItems() )
        {
            if( item->Type() == PCB_SHAPE_T )
                addShape( static_cast<const PCB_SHAPE*>( item ), ci, true );
            else if( item->Type() == PCB_TEXT_T )
            {
                const PCB_TEXT* t = static_cast<const PCB_TEXT*>( item );
                if( t->IsVisible() )
                    addText( t, t->GetLayer(), ci, false, false );
            }
        }

        for( const PCB_FIELD* field : fp->GetFields() )
        {
            if( !field || !field->IsVisible() )
                continue;
            if( field->GetText().IsEmpty() )
                continue;

            wxString shown = field->GetShownText( false );
            addText( field, field->GetLayer(), ci, field->IsReference(), field->IsValue(), &shown );
        }

        // 3D models -> embedded Models/* + ComponentBodies6 / ShapeBasedComponentBodies6.
        if( !fp->Models().empty() )
        {
            BOX2I bbox;
            bool  haveBounds = false;

            for( const PAD* pad : fp->Pads() )
            {
                BOX2I pb = pad->GetBoundingBox();

                if( !haveBounds )
                {
                    bbox = pb;
                    haveBounds = true;
                }
                else
                {
                    bbox.Merge( pb );
                }
            }

            if( !haveBounds )
                bbox = fp->GetBoundingBox();

            double altX0 = static_cast<double>( ToRaw( bbox.GetX() ) );
            double altX1 = static_cast<double>( ToRaw( bbox.GetRight() ) );
            double altY0 = static_cast<double>( -ToRaw( bbox.GetBottom() ) );
            double altY1 = static_cast<double>( -ToRaw( bbox.GetY() ) );

            std::vector<std::pair<double, double>> outline = {
                { altX0, altY0 }, { altX1, altY0 }, { altX1, altY1 }, { altX0, altY1 }
            };

            bool   bottom = fp->IsFlipped();
            double frot = fp->GetOrientationDegrees();
            double fx = pcbIUScale.IUTomm( fp->GetPosition().x );
            double fy = pcbIUScale.IUTomm( fp->GetPosition().y );
            double rad = frot * M_PI / 180.0;
            double cs = std::cos( rad );
            double sn = std::sin( rad );

            for( const FP_3DMODEL& mdl : fp->Models() )
            {
                if( !mdl.m_Show || mdl.m_Filename.IsEmpty() )
                    continue;

                std::string          mname;
                std::vector<uint8_t> mdata;

                if( !ResolveModelData( aBoard, fp, mdl.m_Filename, mname, mdata ) || mdata.empty() )
                    continue;

                uint32_t checksum = ComputeAltiumChecksum( mdata );
                double   rotX = -mdl.m_Rotation.x;
                double   rotY = -mdl.m_Rotation.y;
                double   rotZ = -mdl.m_Rotation.z;
                double   dzMils = mdl.m_Offset.z * 39.37007874015748;

                std::string key = mname + "|" + std::to_string( checksum )
                                + "|" + FormatFixedValue( rotX, 3 )
                                + "|" + FormatFixedValue( rotY, 3 )
                                + "|" + FormatFixedValue( rotZ, 3 )
                                + "|" + FormatDistanceValue( dzMils );

                int      defIndex = 0;
                auto     defIt = modelDefIndex.find( key );

                if( defIt == modelDefIndex.end() )
                {
                    ALT_MODEL_DEF def;
                    def.name = mname;
                    def.guid = MakeGuidString( "model:" + key + ":"
                                               + std::to_string( modelDefs.size() ) );
                    def.checksum = checksum;
                    def.rotX = rotX;
                    def.rotY = rotY;
                    def.rotZ = rotZ;
                    def.dzMils = dzMils;

                    if( !ZlibCompressData( mdata, def.compressed ) )
                        continue;

                    defIndex = static_cast<int>( modelDefs.size() );
                    modelDefs.push_back( std::move( def ) );
                    modelDefIndex[key] = defIndex;
                }
                else
                {
                    defIndex = defIt->second;
                }

                // Model offset is stored in the footprint's local frame; rotate it
                // into board coordinates, then convert KiCad mm to Altium mils (Y up).
                double ox = mdl.m_Offset.x;
                double oy = mdl.m_Offset.y;
                double rx = ox * cs + oy * sn;
                double ry = -ox * sn + oy * cs;
                double boardXmm = fx + rx;
                double boardYmm = fy + ry;

                ALT_BODY_INSTANCE inst;
                inst.component = ci;
                inst.bottom = bottom;
                inst.modelDefIndex = defIndex;
                inst.model2dX = boardXmm * 39.37007874015748;
                inst.model2dY = -boardYmm * 39.37007874015748;
                inst.rotX = rotX;
                inst.rotY = rotY;
                inst.rotZTotal = bottom ? ( rotZ - frot ) : ( rotZ + frot );
                inst.dzMils = dzMils;
                inst.outline = outline;
                bodyInstances.push_back( std::move( inst ) );
            }
        }
    }
    components.WriteTo( cfb, SecName( "Components6" ) );
    pads.WriteTo( cfb, SecName( "Pads6" ) );

    // Models/* (embedded metadata + zlib payload streams) and component bodies.
    if( g_legacyV5 )
    {
        for( const ALT_BODY_INSTANCE& inst : bodyInstances )
        {
            const ALT_MODEL_DEF& def = modelDefs[inst.modelDefIndex];
            bodies.Add( BUF{ MakeComponentBodyRecord( def, inst, false ) } );
        }

        bodies.WriteTo( cfb, "ComponentBodies" );
    }
    else
    {
        STREAM_BUNDLE modelRecords;

        for( const ALT_MODEL_DEF& def : modelDefs )
            modelRecords.Add( BUF{ MakeModelRecord( def ) } );

        modelRecords.WriteTo( cfb, "Models" );

        STREAM_BUNDLE noEmbedEmpty;
        noEmbedEmpty.WriteTo( cfb, "ModelsNoEmbed" );

        for( size_t ii = 0; ii < modelDefs.size(); ++ii )
            cfb.AddStream( "Models/" + std::to_string( ii ), modelDefs[ii].compressed );

        for( const ALT_BODY_INSTANCE& inst : bodyInstances )
        {
            const ALT_MODEL_DEF& def = modelDefs[inst.modelDefIndex];
            bodies.Add( BUF{ MakeComponentBodyRecord( def, inst, false ) } );
            shapeBodies.Add( BUF{ MakeComponentBodyRecord( def, inst, true ) } );
        }

        bodies.WriteTo( cfb, "ComponentBodies6" );
        shapeBodies.WriteTo( cfb, "ShapeBasedComponentBodies6" );
    }

    // Board tracks, arcs, vias.
    STREAM_BUNDLE vias;

    for( const PCB_TRACK* item : aBoard->Tracks() )
    {
        int net = netOf( item->GetNetCode() );

        if( item->Type() == PCB_VIA_T )
        {
            const PCB_VIA* via = static_cast<const PCB_VIA*>( item );
            PCB_LAYER_ID top = via->TopLayer();
            PCB_LAYER_ID bottom = via->BottomLayer();
            vias.Add( MakeViaRecord( top, bottom, net, via->GetPosition().x, via->GetPosition().y,
                                     via->GetWidth( top ), via->GetDrill() ) );
        }
        else if( item->Type() == PCB_ARC_T )
        {
            const PCB_ARC* arc = static_cast<const PCB_ARC*>( item );
            addArcFrom3Pts( arc->GetLayer(), net, 0xFFFF, arc->GetStart(), arc->GetMid(),
                            arc->GetEnd(), arc->GetWidth() );
        }
        else
        {
            addTrack( item->GetLayer(), net, 0xFFFF, item->GetStart(), item->GetEnd(),
                      item->GetWidth() );
        }
    }

    // Board drawings.
    for( const BOARD_ITEM* item : aBoard->Drawings() )
    {
        if( item->Type() == PCB_SHAPE_T )
        {
            const PCB_SHAPE* shape = static_cast<const PCB_SHAPE*>( item );

            // Export Edge.Cuts on Keep-Out as well so the Keep-Out layer has
            // its outline elements; Board6 also carries the board outline polygon.
            addShape( shape, 0xFFFF, false );
        }
        else if( item->Type() == PCB_TEXT_T )
        {
            const PCB_TEXT* text = static_cast<const PCB_TEXT*>( item );
            if( text->IsVisible() )
                addText( text, text->GetLayer(), 0xFFFF, false, false );
        }
    }

    // Zones: export filled polygons as board regions.
    for( const ZONE* zone : aBoard->Zones() )
    {
        if( zone->GetIsRuleArea() )
            continue;

        int net = netOf( zone->GetNetCode() );

        for( int li = F_Cu; li <= B_Cu; ++li )
        {
            PCB_LAYER_ID layer = static_cast<PCB_LAYER_ID>( li );
            if( !IsCopperLayer( layer ) || !zone->IsOnLayer( layer ) )
                continue;

            if( zone->HasFilledPolysForLayer( layer ) )
            {
                std::shared_ptr<SHAPE_POLY_SET> fill = zone->GetFilledPolysList( layer );
                if( !fill )
                    continue;

                for( int oi = 0; oi < fill->OutlineCount(); ++oi )
                {
                    std::vector<SHAPE_LINE_CHAIN> holes;
                    for( int hi = 0; hi < fill->HoleCount( oi ); ++hi )
                        holes.push_back( fill->CHole( oi, hi ) );

                    regions.Add( MakeExtendedRegionRecord( layer, net, 0xFFFF,
                                                           fill->COutline( oi ), holes ) );
                }
            }
        }
    }

    tracks.WriteTo( cfb, SecName( "Tracks6" ) );
    arcs.WriteTo( cfb, SecName( "Arcs6" ) );
    vias.WriteTo( cfb, SecName( "Vias6" ) );
    texts.WriteTo( cfb, SecName( "Texts6" ) );
    regions.WriteTo( cfb, SecName( "ShapeBasedRegions6" ) );

    // Required but currently empty streams.
    STREAM_BUNDLE empty;
    empty.WriteTo( cfb, SecName( "Classes6" ) );
    empty.WriteTo( cfb, SecName( "Rules6" ) );
    empty.WriteTo( cfb, SecName( "Dimensions6" ) );
    empty.WriteTo( cfb, SecName( "Polygons6" ) );
    empty.WriteTo( cfb, SecName( "Fills6" ) );
    if( !g_legacyV5 )
        empty.WriteTo( cfb, "Regions6" );
    else
    {
        empty.WriteTo( cfb, "WideStrings" );
        empty.WriteTo( cfb, "EmbeddedFonts" );
        empty.WriteTo( cfb, "Advanced Placer Options" );
        empty.WriteTo( cfb, "Design Rule Checker Options" );
        empty.WriteTo( cfb, "Pin Swap Options" );
        empty.WriteTo( cfb, "Connections" );
        empty.WriteTo( cfb, "FromTos" );
        empty.WriteTo( cfb, "DifferentialPairs" );
        empty.WriteTo( cfb, "Coordinates" );
        empty.WriteTo( cfb, "EmbeddedBoards" );
        empty.WriteTo( cfb, "Embeddeds" );
    }

    if( !cfb.Write( Utf8( aPath ) ) )
    {
        if( aError )
            *aError = "Failed to write Altium PcbDoc container";
        return false;
    }

    return true;
}


namespace
{
std::string AsciiMils( double aMils )
{
    return FormatFixedValue( aMils, 4 ) + "mil";
}

std::string AsciiClean( const std::string& aText )
{
    std::string out = aText;
    for( char& c : out )
    {
        if( c == '\r' || c == '\n' || c == '|' )
            c = ' ';
    }
    return out;
}
} // anonymous namespace

bool ExportPcbDocAscii( BOARD* aBoard, const wxString& aPath, wxString* aError )
{
    // Net names/indices match the binary exporter.
    std::map<int, wxString> netNamesByCode;

    auto addNetCode = [&]( int aCode )
    {
        if( aCode <= 0 || netNamesByCode.count( aCode ) )
            return;
        const NETINFO_ITEM* ni = aBoard->FindNet( aCode );
        if( ni && !ni->GetNetname().IsEmpty() )
            netNamesByCode[aCode] = ni->GetNetname();
    };

    for( const PCB_TRACK* track : aBoard->Tracks() )
        addNetCode( track->GetNetCode() );
    for( const FOOTPRINT* fp : aBoard->Footprints() )
        for( const PAD* pad : fp->Pads() )
            addNetCode( pad->GetNetCode() );
    for( const ZONE* zone : aBoard->Zones() )
        addNetCode( zone->GetNetCode() );

    std::vector<std::pair<wxString, int>> netList;
    for( const auto& [code, name] : netNamesByCode )
        netList.emplace_back( name, code );
    std::sort( netList.begin(), netList.end(),
               []( const auto& a, const auto& b ) { return a.first < b.first; } );

    std::map<int, int> netIndex;
    for( size_t ii = 0; ii < netList.size(); ++ii )
        netIndex[netList[ii].second] = static_cast<int>( ii );

    auto netOf = [&]( int aCode ) -> int
    {
        auto it = netIndex.find( aCode );
        return it == netIndex.end() ? -1 : it->second;
    };

    wxFile out;

    if( !out.Open( aPath, wxFile::write ) )
    {
        if( aError )
            *aError = "Failed to open ASCII PcbDoc for writing";
        return false;
    }

    auto writeRec = [&]( const std::string& aLine )
    {
        out.Write( aLine.data(), aLine.size() );
        out.Write( "\r\n", 2 );
    };

    auto addField = []( std::string& aRec, const std::string& aKey, const std::string& aVal )
    {
        aRec += "|";
        aRec += aKey;
        aRec += "=";
        aRec += aVal;
    };

    auto addFieldMils = [&]( std::string& aRec, const std::string& aKey, double aMils )
    {
        addField( aRec, aKey, AsciiMils( aMils ) );
    };

    auto addFieldIU = [&]( std::string& aRec, const std::string& aKey, int aIU, bool aNegate = false )
    {
        double mm = pcbIUScale.IUTomm( aIU );
        addFieldMils( aRec, aKey, ( aNegate ? -mm : mm ) * 39.37007874015748 );
    };

    // ---- Board record ------------------------------------------------------
    {
        PROPS props;
        AddProp( props, "SELECTION", "FALSE" );
        AddProp( props, "LAYER", "TOP" );
        AddProp( props, "LOCKED", "TRUE" );
        AddProp( props, "POLYGONOUTLINE", "FALSE" );
        AddProp( props, "USERROUTED", "TRUE" );
        AddProp( props, "KEEPOUT", "FALSE" );
        AddProp( props, "UNIONINDEX", "0" );
        AddProp( props, "FILENAME", "empty.$$$" );
        AddProp( props, "KIND", "Protel_Advanced_PCB" );
        AddProp( props, "VERSION", "5.01" );
        AddProp( props, "DATE", "1/1/2026" );
        AddProp( props, "TIME", "12:00:00 PM" );
        AddProp( props, "ORIGINX", "0mil" );
        AddProp( props, "ORIGINY", "0mil" );
        AddProp( props, "SHEETX", "1000mil" );
        AddProp( props, "SHEETY", "1000mil" );
        AddProp( props, "SHEETWIDTH", "10000mil" );
        AddProp( props, "SHEETHEIGHT", "8000mil" );
        AddProp( props, "SHOWSHEET", "FALSE" );

        int copperCount = aBoard->GetCopperLayerCount();
        copperCount = std::clamp( copperCount, 2, 32 );
        AddBoardLayerStackProperties( props, aBoard, copperCount );
        AddLayerCatalogRows( props, aBoard, "LAYER_V8_" );
        AddLayerCatalogRows( props, aBoard, "V9_CACHE_LAYER" );
        AddPhysicalStackProperties( props, aBoard, copperCount );

        SHAPE_POLY_SET outlines;
        if( aBoard->GetBoardPolygonOutlines( outlines, false ) && outlines.OutlineCount() > 0 )
        {
            const SHAPE_LINE_CHAIN& outline = outlines.COutline( 0 );
            int n = outline.PointCount();
            for( int ii = 0; ii < n; ++ii )
            {
                const VECTOR2I& pt = outline.CPoint( ii );
                std::string si = std::to_string( ii );
                AddProp( props, "KIND" + si, "0" );
                AddProp( props, "VX" + si, FormatMil( pt.x ) );
                AddProp( props, "VY" + si, FormatMil( pt.y, true ) );
                AddProp( props, "CX" + si, "0mil" );
                AddProp( props, "CY" + si, "0mil" );
                AddProp( props, "SA" + si, " 0.00000000000000E+0000" );
                AddProp( props, "EA" + si, " 0.00000000000000E+0000" );
                AddProp( props, "R" + si, "0mil" );
            }
            if( n > 0 )
            {
                const VECTOR2I& pt = outline.CPoint( 0 );
                std::string si = std::to_string( n );
                AddProp( props, "KIND" + si, "0" );
                AddProp( props, "VX" + si, FormatMil( pt.x ) );
                AddProp( props, "VY" + si, FormatMil( pt.y, true ) );
                AddProp( props, "CX" + si, "0mil" );
                AddProp( props, "CY" + si, "0mil" );
                AddProp( props, "SA" + si, " 0.00000000000000E+0000" );
                AddProp( props, "EA" + si, " 0.00000000000000E+0000" );
                AddProp( props, "R" + si, "0mil" );
            }
        }

        AddProp( props, "UNIQUEID", "KICADEXP" );

        std::string rec = "|RECORD=Board";
        for( const auto& [k, v] : props )
            addField( rec, k, AsciiClean( v ) );
        writeRec( rec );
    }

    // ---- Nets --------------------------------------------------------------
    for( size_t ii = 0; ii < netList.size(); ++ii )
    {
        std::string rec = "|RECORD=Net";
        addField( rec, "ID", std::to_string( ii ) );
        addField( rec, "INDEXFORSAVE", std::to_string( ii ) );
        addField( rec, "SELECTION", "FALSE" );
        addField( rec, "LAYER", "TOP" );
        addField( rec, "LOCKED", "FALSE" );
        addField( rec, "POLYGONOUTLINE", "FALSE" );
        addField( rec, "USERROUTED", "TRUE" );
        addField( rec, "UNIONINDEX", "0" );
        addField( rec, "PRIMITIVELOCK", "FALSE" );
        addField( rec, "NAME", AsciiClean( Utf8( netList[ii].first ) ) );
        addField( rec, "VISIBLE", "TRUE" );
        addField( rec, "COLOR", "7709086" );
        addField( rec, "LOOPREMOVAL", "TRUE" );
        addField( rec, "OVERRIDECOLORFORDRAW", "FALSE" );
        addField( rec, "JUMPERSVISIBLE", "TRUE" );
        writeRec( rec );
    }

    // ---- Components --------------------------------------------------------
    for( size_t ci = 0; ci < aBoard->Footprints().size(); ++ci )
    {
        const FOOTPRINT* fp = aBoard->Footprints()[ci];
        std::string rec = "|RECORD=Component";
        addField( rec, "ID", std::to_string( ci ) );
        addField( rec, "INDEXFORSAVE", std::to_string( ci ) );
        addField( rec, "SELECTION", "FALSE" );
        addField( rec, "LAYER", fp->IsFlipped() ? "BOTTOM" : "TOP" );
        addField( rec, "LOCKED", fp->IsLocked() ? "TRUE" : "FALSE" );
        addField( rec, "POLYGONOUTLINE", "FALSE" );
        addField( rec, "USERROUTED", "TRUE" );
        addField( rec, "PRIMITIVELOCK", "TRUE" );
        addFieldIU( rec, "X", fp->GetPosition().x );
        addFieldIU( rec, "Y", fp->GetPosition().y, true );
        addField( rec, "PATTERN", AsciiClean( Utf8( wxString::FromUTF8(
                fp->GetFPID().GetLibItemName().c_str() ) ) ) );
        addField( rec, "NAMEON", fp->Reference().IsVisible() ? "TRUE" : "FALSE" );
        addField( rec, "COMMENTON", fp->Value().IsVisible() ? "TRUE" : "FALSE" );
        addField( rec, "GROUPNUM", "0" );
        addField( rec, "COUNT", "0" );
        addField( rec, "ROTATION", FormatFixedValue( fp->GetOrientationDegrees(), 6 ) );
        addField( rec, "UNIONINDEX", "0" );
        addField( rec, "SOURCEFOOTPRINTLIBRARY", "KiCad" );
        addField( rec, "UNIQUEID", "C" + std::to_string( ci + 1 ) );
        addField( rec, "SOURCEDESIGNATOR", AsciiClean( Utf8( fp->GetReference() ) ) );
        addField( rec, "JUMPERSVISIBLE", "TRUE" );
        addField( rec, "SOURCELIBREFERENCE", AsciiClean( Utf8( wxString::FromUTF8(
                fp->GetFPID().GetLibItemName().c_str() ) ) ) );
        addField( rec, "SOURCECOMPONENTLIBRARY", "KiCad" );
        writeRec( rec );
    }

    int trackIdx = 0, arcIdx = 0, viaIdx = 0, padIdx = 0, textIdx = 0;
    int regionIdx = 0, bodyIdx = 0;

    auto writeTrack = [&]( PCB_LAYER_ID aLayer, int aNet, int aComp, const VECTOR2I& aP1,
                           const VECTOR2I& aP2, int aWidth )
    {
        std::string rec = "|RECORD=Track";
        if( aNet >= 0 )
            addField( rec, "NET", std::to_string( aNet ) );
        if( aComp >= 0 )
            addField( rec, "COMPONENT", std::to_string( aComp ) );
        addField( rec, "INDEXFORSAVE", std::to_string( trackIdx++ ) );
        addField( rec, "SELECTION", "FALSE" );
        addField( rec, "LAYER", LayerPropName( aLayer ) );
        addField( rec, "LOCKED", "FALSE" );
        addField( rec, "POLYGONOUTLINE", "FALSE" );
        addField( rec, "USERROUTED", "TRUE" );
        addField( rec, "UNIONINDEX", "0" );
        addField( rec, "SOLDERMASKEXPANSIONMODE", "None" );
        addField( rec, "PASTEMASKEXPANSIONMODE", "None" );
        addFieldIU( rec, "X1", aP1.x );
        addFieldIU( rec, "Y1", aP1.y, true );
        addFieldIU( rec, "X2", aP2.x );
        addFieldIU( rec, "Y2", aP2.y, true );
        addFieldIU( rec, "WIDTH", std::max( 1, aWidth ) );
        addField( rec, "SUBPOLYINDEX", "0" );
        writeRec( rec );
    };

    auto writeArc = [&]( PCB_LAYER_ID aLayer, int aNet, int aComp, const VECTOR2I& aP0,
                         const VECTOR2I& aP1, const VECTOR2I& aP2, int aWidth )
    {
        double x0 = pcbIUScale.IUTomm( aP0.x ) * 39.37007874015748;
        double y0 = -pcbIUScale.IUTomm( aP0.y ) * 39.37007874015748;
        double x1 = pcbIUScale.IUTomm( aP1.x ) * 39.37007874015748;
        double y1 = -pcbIUScale.IUTomm( aP1.y ) * 39.37007874015748;
        double x2 = pcbIUScale.IUTomm( aP2.x ) * 39.37007874015748;
        double y2 = -pcbIUScale.IUTomm( aP2.y ) * 39.37007874015748;
        ARC_ALT arc = ArcFrom3Points( x0, y0, x1, y1, x2, y2 );
        if( !arc.valid )
        {
            writeTrack( aLayer, aNet, aComp, aP0, aP2, aWidth );
            return;
        }

        std::string rec = "|RECORD=Arc";
        if( aNet >= 0 )
            addField( rec, "NET", std::to_string( aNet ) );
        if( aComp >= 0 )
            addField( rec, "COMPONENT", std::to_string( aComp ) );
        addField( rec, "INDEXFORSAVE", std::to_string( arcIdx++ ) );
        addField( rec, "SELECTION", "FALSE" );
        addField( rec, "LAYER", LayerPropName( aLayer ) );
        addField( rec, "LOCKED", "FALSE" );
        addField( rec, "POLYGONOUTLINE", "FALSE" );
        addField( rec, "USERROUTED", "TRUE" );
        addField( rec, "UNIONINDEX", "0" );
        addField( rec, "SOLDERMASKEXPANSIONMODE", "None" );
        addField( rec, "PASTEMASKEXPANSIONMODE", "None" );
        addFieldMils( rec, "LOCATION.X", arc.cx );
        addFieldMils( rec, "LOCATION.Y", arc.cy );
        addFieldMils( rec, "RADIUS", arc.radius );
        addField( rec, "STARTANGLE", FormatFixedValue( arc.startAngle, 6 ) );
        addField( rec, "ENDANGLE", FormatFixedValue( arc.endAngle, 6 ) );
        addFieldIU( rec, "WIDTH", std::max( 1, aWidth ) );
        addField( rec, "SUBPOLYINDEX", "0" );
        writeRec( rec );
    };

    auto writeCircleArc = [&]( PCB_LAYER_ID aLayer, int aNet, int aComp, const VECTOR2I& aCenter,
                               int aRadius, int aWidth )
    {
        double cx = pcbIUScale.IUTomm( aCenter.x ) * 39.37007874015748;
        double cy = -pcbIUScale.IUTomm( aCenter.y ) * 39.37007874015748;
        double r = pcbIUScale.IUTomm( aRadius ) * 39.37007874015748;

        std::string rec = "|RECORD=Arc";
        if( aNet >= 0 ) addField( rec, "NET", std::to_string( aNet ) );
        if( aComp >= 0 ) addField( rec, "COMPONENT", std::to_string( aComp ) );
        addField( rec, "INDEXFORSAVE", std::to_string( arcIdx++ ) );
        addField( rec, "SELECTION", "FALSE" );
        addField( rec, "LAYER", LayerPropName( aLayer ) );
        addField( rec, "LOCKED", "FALSE" );
        addField( rec, "POLYGONOUTLINE", "FALSE" );
        addField( rec, "USERROUTED", "TRUE" );
        addField( rec, "UNIONINDEX", "0" );
        addField( rec, "SOLDERMASKEXPANSIONMODE", "None" );
        addField( rec, "PASTEMASKEXPANSIONMODE", "None" );
        addFieldMils( rec, "LOCATION.X", cx );
        addFieldMils( rec, "LOCATION.Y", cy );
        addFieldMils( rec, "RADIUS", r );
        addField( rec, "STARTANGLE", "0" );
        addField( rec, "ENDANGLE", "360" );
        addFieldIU( rec, "WIDTH", std::max( 1, aWidth ) );
        addField( rec, "SUBPOLYINDEX", "0" );
        writeRec( rec );
    };

    auto writeRegion = [&]( PCB_LAYER_ID aLayer, int aNet, int aComp,
                            const SHAPE_LINE_CHAIN& aOutline )
    {
        int n = aOutline.PointCount();
        if( n < 3 )
            return;

        bool closed = aOutline.CPoint( 0 ) == aOutline.CPoint( n - 1 );
        int count = closed ? n : n + 1;

        std::string rec = "|RECORD=Region";
        if( aNet >= 0 ) addField( rec, "NET", std::to_string( aNet ) );
        if( aComp >= 0 ) addField( rec, "COMPONENT", std::to_string( aComp ) );
        addField( rec, "INDEXFORSAVE", std::to_string( regionIdx++ ) );
        addField( rec, "SELECTION", "FALSE" );
        addField( rec, "LAYER", LayerPropName( aLayer ) );
        addField( rec, "LOCKED", "FALSE" );
        addField( rec, "POLYGONOUTLINE", "FALSE" );
        addField( rec, "USERROUTED", "TRUE" );
        addField( rec, "UNIONINDEX", "0" );
        addField( rec, "SOLDERMASKEXPANSIONMODE", "None" );
        addField( rec, "PASTEMASKEXPANSIONMODE", "None" );
        addField( rec, "NAME", " " );
        addField( rec, "KIND", "0" );
        addField( rec, "SUBPOLYINDEX", "-1" );
        addField( rec, "ARCRESOLUTION", "0.5mil" );
        addField( rec, "ISSHAPEBASED", "TRUE" );
        addField( rec, "MAINCONTOURVERTEXCOUNT", std::to_string( count ) );
        for( int ii = 0; ii < count; ++ii )
        {
            const VECTOR2I& pt = aOutline.CPoint( ii % n );
            std::string si = std::to_string( ii );
            addField( rec, "KIND" + si, "0" );
            addFieldIU( rec, "VX" + si, pt.x );
            addFieldIU( rec, "VY" + si, pt.y, true );
            addField( rec, "CX" + si, "0mil" );
            addField( rec, "CY" + si, "0mil" );
            addField( rec, "SA" + si, " 0.00000000000000E+0000" );
            addField( rec, "EA" + si, " 0.00000000000000E+0000" );
            addField( rec, "R" + si, "0mil" );
        }
        addField( rec, "HOLECOUNT", "0" );
        addField( rec, "LOCKED", "FALSE" );
        writeRec( rec );
    };

    auto writeShape = [&]( const PCB_SHAPE* aShape, int aComp )
    {
        PCB_LAYER_ID layer = aShape->GetLayer();
        int net = aComp >= 0 ? -1 : netOf( aShape->GetNetCode() );
        int width = std::max( 1, aShape->GetWidth() );

        switch( aShape->GetShape() )
        {
        case SHAPE_T::SEGMENT:
            writeTrack( layer, net, aComp, aShape->GetStart(), aShape->GetEnd(), width );
            break;
        case SHAPE_T::RECTANGLE:
        {
            std::vector<VECTOR2I> corners = aShape->GetRectCorners();
            for( size_t ii = 0; ii < corners.size(); ++ii )
                writeTrack( layer, net, aComp, corners[ii],
                            corners[( ii + 1 ) % corners.size()], width );
            break;
        }
        case SHAPE_T::ARC:
            writeArc( layer, net, aComp, aShape->GetStart(), aShape->GetArcMid(),
                      aShape->GetEnd(), width );
            break;
        case SHAPE_T::CIRCLE:
            writeCircleArc( layer, net, aComp, aShape->GetCenter(), aShape->GetRadius(), width );
            break;
        case SHAPE_T::POLY:
        {
            const SHAPE_POLY_SET& ps = aShape->GetPolyShape();
            if( aShape->GetFillMode() != FILL_T::NO_FILL )
            {
                for( int oi = 0; oi < ps.OutlineCount(); ++oi )
                    writeRegion( layer, net, aComp, ps.COutline( oi ) );
            }
            else
            {
                for( int oi = 0; oi < ps.OutlineCount(); ++oi )
                {
                    const SHAPE_LINE_CHAIN& chain = ps.COutline( oi );
                    int pts = chain.PointCount();
                    for( int ii = 0; ii < pts; ++ii )
                        writeTrack( layer, net, aComp, chain.CPoint( ii ),
                                    chain.CPoint( ( ii + 1 ) % pts ), width );
                }
            }
            break;
        }
        case SHAPE_T::BEZIER:
        {
            const std::vector<VECTOR2I>& pts = aShape->GetBezierPoints();
            for( size_t ii = 0; ii + 1 < pts.size(); ++ii )
                writeTrack( layer, net, aComp, pts[ii], pts[ii + 1], width );
            break;
        }
        default:
            break;
        }
    };

    auto writeText = [&]( const EDA_TEXT* aTextItem, PCB_LAYER_ID aLayer, int aComp,
                          bool aDesignator, bool aComment, const wxString* aTextOverride = nullptr )
    {
        wxString textValue = aTextOverride ? *aTextOverride : aTextItem->GetText();
        std::string rec = "|RECORD=Text";
        if( aComp >= 0 )
            addField( rec, "COMPONENT", std::to_string( aComp ) );
        addField( rec, "INDEXFORSAVE", std::to_string( textIdx++ ) );
        addField( rec, "SELECTION", "FALSE" );
        addField( rec, "LAYER", LayerPropName( aLayer ) );
        addField( rec, "LOCKED", "FALSE" );
        addField( rec, "POLYGONOUTLINE", "FALSE" );
        addField( rec, "USERROUTED", "TRUE" );
        addField( rec, "UNIONINDEX", "0" );
        addFieldIU( rec, "X", aTextItem->GetTextPos().x );
        addFieldIU( rec, "Y", aTextItem->GetTextPos().y, true );
        addFieldIU( rec, "HEIGHT", aTextItem->GetTextHeight() );
        addField( rec, "FONT", "DEFAULT" );
        addField( rec, "ROTATION", FormatFixedValue( aTextItem->GetTextAngleDegrees(), 6 ) );
        addField( rec, "MIRROR", "FALSE" );
        addField( rec, "TEXT", AsciiClean( Utf8( textValue ) ) );
        addFieldIU( rec, "WIDTH", std::max( 1, aTextItem->GetTextThickness() ) );
        addField( rec, "USETTFONTS", "FALSE" );
        addField( rec, "BOLD", aTextItem->IsBold() ? "TRUE" : "FALSE" );
        addField( rec, "ITALIC", aTextItem->IsItalic() ? "TRUE" : "FALSE" );
        addField( rec, "INVERTED", "FALSE" );
        addField( rec, "FONTNAME", "Arial" );
        addField( rec, "TEXTKIND", "0" );
        addField( rec, "JUSTIFICATIONCENETERX", AsciiMils( 0.0 ) );
        addField( rec, "JUSTIFICATIONCENETERY", AsciiMils( 0.0 ) );
        writeRec( rec );
    };

    // Footprints: pads, graphics, texts and 3D bodies.
    for( size_t ci = 0; ci < aBoard->Footprints().size(); ++ci )
    {
        const FOOTPRINT* fp = aBoard->Footprints()[ci];

        for( const PAD* pad : fp->Pads() )
        {
            PAD_ATTRIB attrib = pad->GetAttribute();
            bool through = attrib == PAD_ATTRIB::PTH || attrib == PAD_ATTRIB::NPTH;
            PCB_LAYER_ID copperLayer = F_Cu;
            if( pad->IsOnLayer( B_Cu ) && !pad->IsOnLayer( F_Cu ) )
                copperLayer = B_Cu;


            std::string layerToken = through ? "MULTILAYER" : LayerPropName( copperLayer );

            VECTOR2I size = pad->GetSize( F_Cu );
            VECTOR2I drill = pad->GetDrillSize();
            int hole = std::max( 0, std::min( drill.x, drill.y ) );
            bool plated = hole > 0 && attrib != PAD_ATTRIB::NPTH;
            PAD_SHAPE shape = pad->GetShape( F_Cu );

            std::string shapeName = "RECTANGLE";
            double ratio = 0.0;
            switch( shape )
            {
            case PAD_SHAPE::CIRCLE:
            case PAD_SHAPE::OVAL: shapeName = "ROUND"; break;
            case PAD_SHAPE::ROUNDRECT:
                shapeName = "ROUNDEDRECTANGLE";
                ratio = pad->GetRoundRectRadiusRatio( F_Cu );
                break;
            case PAD_SHAPE::CHAMFERED_RECT: shapeName = "OCTAGONAL"; break;
            default: shapeName = "RECTANGLE"; break;
            }

            auto pasteMargin = pad->GetLocalSolderPasteMargin();
            auto solderMargin = pad->GetLocalSolderMaskMargin();
            double pasteMils = pasteMargin.has_value()
                    ? pcbIUScale.IUTomm( *pasteMargin ) * 39.37007874015748 : 0.0;
            double solderMils = solderMargin.has_value()
                    ? pcbIUScale.IUTomm( *solderMargin ) * 39.37007874015748 : 0.0;

            int net = netOf( pad->GetNetCode() );
            std::string rec = "|RECORD=Pad";
            if( net >= 0 ) addField( rec, "NET", std::to_string( net ) );
            addField( rec, "COMPONENT", std::to_string( ci ) );
            addField( rec, "INDEXFORSAVE", std::to_string( padIdx++ ) );
            addField( rec, "SELECTION", "FALSE" );
            addField( rec, "LAYER", layerToken );
            addField( rec, "LOCKED", "FALSE" );
            addField( rec, "POLYGONOUTLINE", "FALSE" );
            addField( rec, "USERROUTED", "TRUE" );
            addField( rec, "UNIONINDEX", "0" );
            addField( rec, "SOLDERMASKEXPANSIONMODE", solderMargin.has_value() ? "Manual" : "Rule" );
            addField( rec, "PASTEMASKEXPANSIONMODE", pasteMargin.has_value() ? "Manual" : "Rule" );
            addField( rec, "NAME", AsciiClean( Utf8( pad->GetNumber() ) ) );
            addFieldIU( rec, "X", pad->GetPosition().x );
            addFieldIU( rec, "Y", pad->GetPosition().y, true );
            addFieldIU( rec, "XSIZE", size.x );
            addFieldIU( rec, "YSIZE", size.y );
            addField( rec, "SHAPE", shapeName );
            addFieldIU( rec, "HOLESIZE", hole );
            addField( rec, "ROTATION", FormatFixedValue( pad->GetOrientationDegrees(), 6 ) );
            addField( rec, "PLATED", plated ? "TRUE" : "FALSE" );
            addField( rec, "DAISYCHAIN", "Load" );
            addField( rec, "SOLDERMASKEXPANSION_MANUAL", AsciiMils( solderMils ) );
            addField( rec, "PASTEMASKEXPANSION_MANUAL", AsciiMils( pasteMils ) );
            addField( rec, "CSE", AsciiMils( solderMils ) );
            addField( rec, "CPE", AsciiMils( pasteMils ) );
            addField( rec, "PADMODE", "0" );
            addField( rec, "DRILLTYPE", "0" );
            addField( rec, "HOLETYPE", "0" );
            addField( rec, "HOLEWIDTH", "0mil" );
            addField( rec, "HOLEROTATION", "0" );
            addField( rec, "UNIQUEID", "P" + std::to_string( padIdx ) );

            if( shape == PAD_SHAPE::ROUNDRECT )
            {
                int corner = static_cast<int>(
                        std::clamp( std::lround( ratio * 200.0 ), 0L, 100L ) );
                addField( rec, "OVERRIDEWITHV6_6SHAPES", "TRUE" );
                addField( rec, "TOPLAYERSHAPE", "ROUNDEDRECTANGLE" );
                addField( rec, "TOPLAYERCRPCT", std::to_string( corner ) );
                for( int ii = 1; ii <= 30; ++ii )
                {
                    addField( rec, "MIDLAYER" + std::to_string( ii ) + "SHAPE", "ROUNDEDRECTANGLE" );
                    addField( rec, "MIDLAYER" + std::to_string( ii ) + "CRPCT", std::to_string( corner ) );
                }
                addField( rec, "BOTTOMLAYERSHAPE", "ROUNDEDRECTANGLE" );
                addField( rec, "BOTTOMLAYERCRPCT", std::to_string( corner ) );
            }
            writeRec( rec );
        }

        for( const BOARD_ITEM* item : fp->GraphicalItems() )
        {
            if( item->Type() == PCB_SHAPE_T )
                writeShape( static_cast<const PCB_SHAPE*>( item ), static_cast<int>( ci ) );
            else if( item->Type() == PCB_TEXT_T )
            {
                const PCB_TEXT* t = static_cast<const PCB_TEXT*>( item );
                if( t->IsVisible() )
                    writeText( t, t->GetLayer(), static_cast<int>( ci ), false, false );
            }
        }

        for( const PCB_FIELD* field : fp->GetFields() )
        {
            if( !field || !field->IsVisible() || field->GetText().IsEmpty() )
                continue;
            wxString shown = field->GetShownText( false );
            writeText( field, field->GetLayer(), static_cast<int>( ci ), field->IsReference(),
                       field->IsValue(), &shown );
        }

        // 3D body metadata (ASCII has no embedded binary model streams).
        if( !fp->Models().empty() )
        {
            BOX2I bbox;
            bool haveBounds = false;
            for( const PAD* pad : fp->Pads() )
            {
                BOX2I pb = pad->GetBoundingBox();
                if( !haveBounds ) { bbox = pb; haveBounds = true; }
                else bbox.Merge( pb );
            }
            if( !haveBounds ) bbox = fp->GetBoundingBox();

            double altX0 = static_cast<double>( ToRaw( bbox.GetX() ) );
            double altX1 = static_cast<double>( ToRaw( bbox.GetRight() ) );
            double altY0 = static_cast<double>( -ToRaw( bbox.GetBottom() ) );
            double altY1 = static_cast<double>( -ToRaw( bbox.GetY() ) );
            bool bottom = fp->IsFlipped();
            double frot = fp->GetOrientationDegrees();
            double rad = frot * M_PI / 180.0;
            double cs = std::cos( rad ), sn = std::sin( rad );
            double fx = pcbIUScale.IUTomm( fp->GetPosition().x );
            double fy = pcbIUScale.IUTomm( fp->GetPosition().y );

            for( const FP_3DMODEL& mdl : fp->Models() )
            {
                if( !mdl.m_Show || mdl.m_Filename.IsEmpty() )
                    continue;
                std::string mname;
                std::vector<uint8_t> mdata;
                if( !ResolveModelData( aBoard, fp, mdl.m_Filename, mname, mdata ) || mdata.empty() )
                    continue;
                uint32_t checksum = ComputeAltiumChecksum( mdata );
                double rotX = -mdl.m_Rotation.x, rotY = -mdl.m_Rotation.y, rotZ = -mdl.m_Rotation.z;
                double dzMils = mdl.m_Offset.z * 39.37007874015748;
                double ox = mdl.m_Offset.x, oy = mdl.m_Offset.y;
                double rx = ox * cs + oy * sn, ry = -ox * sn + oy * cs;
                double model2dX = ( fx + rx ) * 39.37007874015748;
                double model2dY = -( fy + ry ) * 39.37007874015748;
                double rotZTotal = bottom ? ( rotZ - frot ) : ( rotZ + frot );

                double pts[4][2] = { { altX0, altY0 }, { altX1, altY0 },
                                     { altX1, altY1 }, { altX0, altY1 } };
                std::string identifier;
                for( unsigned char c : mname )
                {
                    if( !identifier.empty() ) identifier += ",";
                    identifier += std::to_string( static_cast<int>( c ) );
                }
                std::string guid = MakeGuidString( "ascii-model:" + mname + ":"
                                                   + std::to_string( bodyIdx ) );

                std::string rec = "RECORD=ComponentBody";
                addField( rec, "COMPONENT", std::to_string( ci ) );
                addField( rec, "INDEXFORSAVE", std::to_string( bodyIdx++ ) );
                addField( rec, "SELECTION", "FALSE" );
                addField( rec, "LAYER", bottom ? "MECHANICAL14" : "MECHANICAL13" );
                addField( rec, "LOCKED", "FALSE" );
                addField( rec, "POLYGONOUTLINE", "FALSE" );
                addField( rec, "USERROUTED", "TRUE" );
                addField( rec, "UNIONINDEX", "0" );
                addField( rec, "NAME", AsciiClean( mname ) );
                addField( rec, "KIND", "0" );
                addField( rec, "SUBPOLYINDEX", "-1" );
                addField( rec, "ARCRESOLUTION", "0.5mil" );
                addField( rec, "ISSHAPEBASED", "TRUE" );
                addField( rec, "MAINCONTOURVERTEXCOUNT", "4" );
                for( int ii = 0; ii < 4; ++ii )
                {
                    std::string si = std::to_string( ii );
                    addField( rec, "KIND" + si, "0" );
                    addFieldMils( rec, "VX" + si, pts[ii][0] / 10000.0 );
                    addFieldMils( rec, "VY" + si, pts[ii][1] / 10000.0 );
                    addField( rec, "CX" + si, "0mil" );
                    addField( rec, "CY" + si, "0mil" );
                    addField( rec, "SA" + si, " 0.00000000000000E+0000" );
                    addField( rec, "EA" + si, " 0.00000000000000E+0000" );
                    addField( rec, "R" + si, "0mil" );
                }
                addField( rec, "HOLECOUNT", "0" );
                addField( rec, "BODYPROJECTION", bottom ? "1" : "0" );
                addField( rec, "STANDOFFHEIGHT", "0.0000mil" );
                addField( rec, "OVERALLHEIGHT", FormatMil4( pcbIUScale.mmToIU( 1.0 ) ) );
                addField( rec, "BODYCOLOR3D", "8421504" );
                addField( rec, "BODYOPACITY3D", "1.0" );
                addField( rec, "IDENTIFIER", identifier );
                addField( rec, "TEXTURE", "" );
                addField( rec, "TEXTURECENTERX", "0mil" );
                addField( rec, "TEXTURECENTERY", "0mil" );
                addField( rec, "TEXTURESIZEX", "0mil" );
                addField( rec, "TEXTURESIZEY", "0mil" );
                addField( rec, "TEXTUREROTATION", " 0.00000000000000E+0000" );
                addField( rec, "MODELID", guid );
                addField( rec, "MODEL.CHECKSUM", std::to_string( checksum ) );
                addField( rec, "MODEL.EMBED", "TRUE" );
                addField( rec, "MODEL.NAME", AsciiClean( mname ) );
                addFieldMils( rec, "MODEL.2D.X", model2dX );
                addFieldMils( rec, "MODEL.2D.Y", model2dY );
                addField( rec, "MODEL.2D.ROTATION", "0.000" );
                addField( rec, "MODEL.3D.ROTX", FormatFixedValue( rotX, 3 ) );
                addField( rec, "MODEL.3D.ROTY", FormatFixedValue( rotY, 3 ) );
                addField( rec, "MODEL.3D.ROTZ", FormatFixedValue( rotZTotal, 3 ) );
                addFieldMils( rec, "MODEL.3D.DZ", dzMils );
                addField( rec, "MODEL.MODELTYPE", "1" );
                addField( rec, "MODEL.MODELSOURCE", "Undefined" );
                writeRec( rec );
            }
        }
    }

    // Board tracks / vias.
    for( const PCB_TRACK* item : aBoard->Tracks() )
    {
        int net = netOf( item->GetNetCode() );
        if( item->Type() == PCB_VIA_T )
        {
            const PCB_VIA* via = static_cast<const PCB_VIA*>( item );
            std::string rec = "|RECORD=Via";
            if( net >= 0 ) addField( rec, "NET", std::to_string( net ) );
            addField( rec, "INDEXFORSAVE", std::to_string( viaIdx++ ) );
            addField( rec, "SELECTION", "FALSE" );
            addField( rec, "LAYER", "MULTILAYER" );
            addField( rec, "LOCKED", "FALSE" );
            addField( rec, "POLYGONOUTLINE", "FALSE" );
            addField( rec, "USERROUTED", "TRUE" );
            addField( rec, "UNIONINDEX", "0" );
            addField( rec, "SOLDERMASKEXPANSIONMODE", "Rule" );
            addField( rec, "PASTEMASKEXPANSIONMODE", "None" );
            addFieldIU( rec, "X", via->GetPosition().x );
            addFieldIU( rec, "Y", via->GetPosition().y, true );
            addFieldIU( rec, "DIAMETER", via->GetWidth( via->TopLayer() ) );
            addFieldIU( rec, "HOLESIZE", via->GetDrill() );
            addField( rec, "STARTLAYER", LayerPropName( via->TopLayer() ) );
            addField( rec, "ENDLAYER", LayerPropName( via->BottomLayer() ) );
            addField( rec, "CCSV", "0" );
            addField( rec, "CPLV", "0" );
            addField( rec, "CCWV", "1" );
            addField( rec, "CENV", "1" );
            addField( rec, "CAGV", "1" );
            addField( rec, "CPEV", "0" );
            addField( rec, "CSEV", "1" );
            addField( rec, "CPCV", "1" );
            addField( rec, "CPRV", "1" );
            writeRec( rec );
        }
        else if( item->Type() == PCB_ARC_T )
        {
            const PCB_ARC* arc = static_cast<const PCB_ARC*>( item );
            writeArc( arc->GetLayer(), net, -1, arc->GetStart(), arc->GetMid(), arc->GetEnd(),
                      arc->GetWidth() );
        }
        else
        {
            writeTrack( item->GetLayer(), net, -1, item->GetStart(), item->GetEnd(),
                        item->GetWidth() );
        }
    }

    // Board drawings (including Edge.Cuts on Keep-Out).
    for( const BOARD_ITEM* item : aBoard->Drawings() )
    {
        if( item->Type() == PCB_SHAPE_T )
            writeShape( static_cast<const PCB_SHAPE*>( item ), -1 );
        else if( item->Type() == PCB_TEXT_T )
        {
            const PCB_TEXT* text = static_cast<const PCB_TEXT*>( item );
            if( text->IsVisible() )
                writeText( text, text->GetLayer(), -1, false, false );
        }
    }

    // Filled zones.
    for( const ZONE* zone : aBoard->Zones() )
    {
        if( zone->GetIsRuleArea() )
            continue;
        int net = netOf( zone->GetNetCode() );
        for( int li = F_Cu; li <= B_Cu; ++li )
        {
            PCB_LAYER_ID layer = static_cast<PCB_LAYER_ID>( li );
            if( !IsCopperLayer( layer ) || !zone->IsOnLayer( layer ) )
                continue;
            if( zone->HasFilledPolysForLayer( layer ) )
            {
                std::shared_ptr<SHAPE_POLY_SET> fill = zone->GetFilledPolysList( layer );
                if( !fill )
                    continue;
                for( int oi = 0; oi < fill->OutlineCount(); ++oi )
                    writeRegion( layer, net, -1, fill->COutline( oi ) );
            }
        }
    }

    out.Close();

    if( aError )
        aError->clear();
    return true;
}

} // namespace ALTIUM
