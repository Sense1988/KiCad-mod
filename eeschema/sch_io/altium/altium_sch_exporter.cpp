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

#include "altium_sch_exporter.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <wx/filename.h>
#include <wx/file.h>

#include <base_units.h>
#include <gal/color4d.h>
#include <lib_symbol.h>
#include <locale_io.h>
#include <page_info.h>
#include <sch_bus_entry.h>
#include <sch_field.h>
#include <sch_junction.h>
#include <sch_label.h>
#include <sch_line.h>
#include <sch_no_connect.h>
#include <sch_pin.h>
#include <sch_screen.h>
#include <sch_shape.h>
#include <sch_sheet.h>
#include <sch_sheet_pin.h>
#include <sch_symbol.h>
#include <sch_text.h>
#include <sch_textbox.h>
#include <symbol.h>
#include <title_block.h>
#include <transform.h>
#include <io/altium/altium_compound_file_writer.h>

namespace
{

using ALTIUM::ALTIUM_SCH_FORMAT;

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

std::string MakePropText( const PROPS& aProps )
{
    std::string s;

    for( const auto& [key, val] : aProps )
    {
        s.push_back( '|' );
        s += key;
        s.push_back( '=' );
        s += val;
    }

    s.push_back( '\0' );
    return s;
}

std::vector<uint8_t> MakeBinaryRecord( const PROPS& aProps )
{
    std::string s = MakePropText( aProps );

    std::vector<uint8_t> out;
    uint32_t len = static_cast<uint32_t>( s.size() );
    out.push_back( static_cast<uint8_t>( len & 0xFF ) );
    out.push_back( static_cast<uint8_t>( ( len >> 8 ) & 0xFF ) );
    out.push_back( static_cast<uint8_t>( ( len >> 16 ) & 0xFF ) );
    out.push_back( static_cast<uint8_t>( ( len >> 24 ) & 0xFF ) );
    out.insert( out.end(), s.begin(), s.end() );
    return out;
}

std::vector<uint8_t> MakeBinaryStream( const PROPS& aHeader,
                                       const std::vector<PROPS>& aRecords )
{
    std::vector<uint8_t> out = MakeBinaryRecord( aHeader );

    for( const PROPS& rec : aRecords )
    {
        std::vector<uint8_t> b = MakeBinaryRecord( rec );
        out.insert( out.end(), b.begin(), b.end() );
    }

    return out;
}

void WriteAscii( const wxString& aPath, const PROPS& aHeader,
                 const std::vector<PROPS>& aRecords )
{
    wxFile out( aPath, wxFile::write );

    if( !out.IsOpened() )
        return;

    out.Write( MakePropText( aHeader ).c_str(), MakePropText( aHeader ).size() - 1 );
    out.Write( "\r\n", 2 );

    for( const PROPS& rec : aRecords )
    {
        std::string s = MakePropText( rec );
        out.Write( s.c_str(), s.size() - 1 );
        out.Write( "\r\n", 2 );
    }
}

// Altium schematic coordinates are in 10-mil units (0.254 mm), Y upwards.
double AltX( int aIU )
{
    return schIUScale.IUTomm( aIU ) / 0.254;
}

// Height of the sheet in internal units: Altium's Y axis goes up from its bottom edge
int g_pageHeightIU = 0;

double AltY( int aIU )
{
    return schIUScale.IUTomm( g_pageHeightIU - aIU ) / 0.254;
}

void AddSplitValue( PROPS& aProps, const std::string& aKey, double aValue )
{
    int64_t whole = static_cast<int64_t>( std::floor( aValue ) );
    int64_t frac = static_cast<int64_t>( std::llround( ( aValue - whole ) * 100000.0 ) );

    if( frac >= 100000 )
    {
        whole += 1;
        frac -= 100000;
    }

    AddProp( aProps, aKey, std::to_string( whole ) );

    if( frac != 0 )
        AddProp( aProps, aKey + "_FRAC", std::to_string( frac ) );
}

void AddCoord( PROPS& aProps, const std::string& aXKey, const std::string& aYKey,
               int aXIU, int aYIU )
{
    AddSplitValue( aProps, aXKey, AltX( aXIU ) );
    AddSplitValue( aProps, aYKey, AltY( aYIU ) );
}

void AddDistance( PROPS& aProps, const std::string& aKey, int aIULength )
{
    AddSplitValue( aProps, aKey, schIUScale.IUTomm( aIULength ) / 0.254 );
}

int AltiumLineWidth( int aWidthIU )
{
    double mils = schIUScale.IUTomm( aWidthIU ) / 0.0254;

    if( mils <= 4.0 )
        return 0;
    if( mils <= 10.0 )
        return 1;
    if( mils <= 20.0 )
        return 2;

    return 3;
}

int AltiumColor( const COLOR4D& aColor )
{
    int r = KiROUND( aColor.r * 255.0 );
    int g = KiROUND( aColor.g * 255.0 );
    int b = KiROUND( aColor.b * 255.0 );

    return ( r & 0xFF ) | ( ( g & 0xFF ) << 8 ) | ( ( b & 0xFF ) << 16 );
}

bool IsUnspecifiedColor( const COLOR4D& aColor )
{
    return aColor == COLOR4D::UNSPECIFIED || aColor.a <= 0.0;
}

// KiCad leaves colours to the theme; Altium's defaults are a dark red outline and a light
// yellow body fill
int AltiumShapeStrokeColor( const COLOR4D& aColor )
{
    constexpr int DEFAULT_STROKE = 128;
    return IsUnspecifiedColor( aColor ) ? DEFAULT_STROKE : AltiumColor( aColor );
}

int AltiumShapeFillColor( const COLOR4D& aColor, FILL_T aFillMode, int aStrokeColor )
{
    constexpr int DEFAULT_FILL = 11599871;  // Altium body fill

    if( aFillMode == FILL_T::FILLED_SHAPE )
        return aStrokeColor;

    return IsUnspecifiedColor( aColor ) ? DEFAULT_FILL : AltiumColor( aColor );
}

int AltiumTextOrientation( const EDA_TEXT* aText )
{
    int angle = KiROUND( aText->GetTextAngleDegrees() );
    angle = ( ( angle % 360 ) + 360 ) % 360;
    return ( angle / 90 ) & 0x03;
}

int AltiumJustification( const EDA_TEXT* aText )
{
    int row = 0;

    switch( aText->GetVertJustify() )
    {
    case GR_TEXT_V_ALIGN_TOP:    row = 2; break;
    case GR_TEXT_V_ALIGN_CENTER: row = 1; break;
    default:                     row = 0; break;
    }

    int col = 0;

    switch( aText->GetHorizJustify() )
    {
    case GR_TEXT_H_ALIGN_CENTER: col = 1; break;
    case GR_TEXT_H_ALIGN_RIGHT:  col = 2; break;
    default:                     col = 0; break;
    }

    return row * 3 + col;
}

std::string MakeUid()
{
    static uint32_t counter = 0x1000;
    char buf[16];
    std::snprintf( buf, sizeof( buf ), "K%07X", counter++ );
    return std::string( buf );
}

std::string FormatAngle( double aAngle )
{
    // Whatever the locale of the user is, the file gets a decimal point
    LOCALE_IO toggle;

    char buf[32];
    std::snprintf( buf, sizeof( buf ), "%.3f", aAngle ); // format:allow
    return std::string( buf );
}

class SCH_RECORDS
{
public:
    int Add( const PROPS& aProps )
    {
        m_records.push_back( aProps );
        return static_cast<int>( m_records.size() - 1 );
    }

    int size() const
    {
        return static_cast<int>( m_records.size() );
    }

    const std::vector<PROPS>& Records() const
    {
        return m_records;
    }

private:
    std::vector<PROPS> m_records;
};

enum class PIN_ELECTRICAL
{
    INPUT = 0,
    BIDI = 1,
    OUTPUT = 2,
    OPEN_COLLECTOR = 3,
    PASSIVE = 4,
    TRISTATE = 5,
    OPEN_EMITTER = 6,
    POWER = 7
};

int AltiumPinElectrical( const SCH_PIN* aPin )
{
    switch( aPin->GetType() )
    {
    case ELECTRICAL_PINTYPE::PT_INPUT:        return static_cast<int>( PIN_ELECTRICAL::INPUT );
    case ELECTRICAL_PINTYPE::PT_BIDI:         return static_cast<int>( PIN_ELECTRICAL::BIDI );
    case ELECTRICAL_PINTYPE::PT_OUTPUT:       return static_cast<int>( PIN_ELECTRICAL::OUTPUT );
    case ELECTRICAL_PINTYPE::PT_OPENCOLLECTOR:
        return static_cast<int>( PIN_ELECTRICAL::OPEN_COLLECTOR );
    case ELECTRICAL_PINTYPE::PT_TRISTATE:     return static_cast<int>( PIN_ELECTRICAL::TRISTATE );
    case ELECTRICAL_PINTYPE::PT_OPENEMITTER:  return static_cast<int>( PIN_ELECTRICAL::OPEN_EMITTER );
    case ELECTRICAL_PINTYPE::PT_POWER_IN:     return static_cast<int>( PIN_ELECTRICAL::POWER );
    case ELECTRICAL_PINTYPE::PT_POWER_OUT:    return static_cast<int>( PIN_ELECTRICAL::POWER );
    default:                                  return static_cast<int>( PIN_ELECTRICAL::PASSIVE );
    }
}

class SCH_EXPORTER
{
public:
    explicit SCH_EXPORTER( SCH_SCREEN* aScreen ) : m_screen( aScreen )
    {
    }

    void Build();

    bool Write( const wxString& aPath, ALTIUM_SCH_FORMAT aFormat, wxString* aError );

private:
    void AddSheetRecord();
    void AddTextRecord( const EDA_TEXT* aText, int aOwnerIndex, int aOwnerPartId,
                        int aIndexInSheet, bool aIsNotAccessible, bool aForceHidden );
    void AddWire( const SCH_LINE* aLine, bool aBus );
    void AddGraphicLine( const SCH_LINE* aLine, int aOwnerIndex, int aOwnerPartId );
    void AddPolyline( const std::vector<VECTOR2I>& aPoints, int aOwnerIndex,
                      int aOwnerPartId, int aColor, int aWidth, bool aFill, int aFillColor,
                      int aIndexInSheet, bool aIsNotAccessible );
    void AddRectangle( const VECTOR2I& aP1, const VECTOR2I& aP2, int aOwnerIndex,
                       int aOwnerPartId, int aColor, int aWidth, bool aFill, int aFillColor,
                       int aIndexInSheet, bool aIsNotAccessible );
    void AddArc( const VECTOR2I& aCenter, int aRadius, double aStartAngle, double aEndAngle,
                 int aOwnerIndex, int aOwnerPartId, int aColor, int aWidth, int aIndexInSheet,
                 bool aIsNotAccessible );
    void AddJunction( const SCH_JUNCTION* aJunction );
    void AddNoConnect( const SCH_NO_CONNECT* aNoConnect );
    void AddLabel( const SCH_LABEL_BASE* aLabel );
    void AddTextBox( const SCH_TEXTBOX* aTextBox );
    void AddBusEntry( const SCH_BUS_ENTRY_BASE* aEntry );
    void AddSheetSymbol( const SCH_SHEET* aSheet );
    void AddSymbol( const SCH_SYMBOL* aSymbol );
    void AddPins( const SCH_SYMBOL* aSymbol, int aComponentIndex );
    void AddSymbolGraphics( const SCH_SYMBOL* aSymbol, int aComponentIndex );
    void AddSymbolFields( const SCH_SYMBOL* aSymbol, int aComponentIndex );
    void AddImplementation( const SCH_SYMBOL* aSymbol, int aComponentIndex );
    void AddFieldRecord( const SCH_SYMBOL* aSymbol, const SCH_FIELD* aField,
                         int aComponentIndex, bool aIsReference );
    void AddPinRecord( const SCH_SYMBOL* aSymbol, const SCH_PIN* aPin, int aComponentIndex );
    void AddTopLevelParameter( const wxString& aName, const wxString& aValue,
                               const wxString& aTitleBlockField, bool aHidden );

    int NextIndexInSheet()
    {
        return m_indexInSheet++;
    }

    SCH_SCREEN* m_screen = nullptr;
    SCH_RECORDS m_records;
    int         m_indexInSheet = 0;
    int         m_sheetIndex = -1;
    int         m_designatorFont = 1;
};

void SCH_EXPORTER::AddTopLevelParameter( const wxString& aName, const wxString& aValue,
                                         const wxString& aTitleBlockField, bool aHidden )
{
    PROPS p;
    AddProp( p, "RECORD", "41" );
    AddProp( p, "IndexInSheet", std::to_string( NextIndexInSheet() ) );
    AddProp( p, "OwnerPartId", "-1" );
    AddProp( p, "Location.X", "0" );
    AddProp( p, "Location.Y", "0" );
    AddProp( p, "Color", "8388608" );
    AddProp( p, "FontID", "1" );
    AddPropW( p, "Text", aValue );
    AddPropW( p, "Name", aName );
    AddProp( p, "UniqueID", MakeUid() );

    if( aHidden )
        AddProp( p, "IsHidden", "T" );

    m_records.Add( p );
}

void SCH_EXPORTER::AddSheetRecord()
{
    PROPS p;
    AddProp( p, "RECORD", "31" );
    AddProp( p, "FontIdCount", "2" );
    AddProp( p, "Size1", "10" );
    AddProp( p, "FontName1", "Times New Roman" );
    AddProp( p, "Size2", "12" );
    AddProp( p, "Bold2", "T" );
    AddProp( p, "FontName2", "Arial" );
    AddProp( p, "UseMBCS", "T" );
    AddProp( p, "IsBOC", "T" );
    AddProp( p, "HotSpotGridOn", "T" );
    AddProp( p, "HotSpotGridSize", "4" );
    AddProp( p, "SystemFont", "1" );
    AddProp( p, "BorderOn", "T" );
    AddProp( p, "SheetNumberSpaceSize", "12" );
    AddProp( p, "AreaColor", "13421772" );
    AddProp( p, "SnapGridOn", "T" );
    AddProp( p, "SnapGridSize", "10" );
    AddProp( p, "VisibleGridOn", "T" );
    AddProp( p, "VisibleGridSize", "10" );
    AddProp( p, "CustomX", "1500" );
    AddProp( p, "CustomY", "950" );
    AddProp( p, "CustomXZones", "6" );
    AddProp( p, "CustomYZones", "4" );
    AddProp( p, "CustomMarginWidth", "20" );
    AddProp( p, "Display_Unit", "0" );

    int sheetStyle = 0;

    if( m_screen )
    {
        const PAGE_INFO& page = m_screen->GetPageSettings();
        wxString type = page.GetTypeAsString();

        if( type == wxS( "A4" ) )
            sheetStyle = 0;
        else if( type == wxS( "A3" ) )
            sheetStyle = 1;
        else if( type == wxS( "A2" ) )
            sheetStyle = 2;
        else if( type == wxS( "A1" ) )
            sheetStyle = 3;
        else if( type == wxS( "A0" ) )
            sheetStyle = 4;
        else if( type == wxS( "A" ) )
            sheetStyle = 5;
        else if( type == wxS( "B" ) )
            sheetStyle = 6;
        else if( type == wxS( "C" ) )
            sheetStyle = 7;
        else if( type == wxS( "D" ) )
            sheetStyle = 8;
        else if( type == wxS( "E" ) )
            sheetStyle = 9;
        else if( type == wxS( "USLetter" ) )
            sheetStyle = 10;
        else if( type == wxS( "USLegal" ) )
            sheetStyle = 11;
        else
            sheetStyle = 12;

        if( page.IsPortrait() )
            AddProp( p, "WorkspaceOrientation", "1" );
    }

    AddProp( p, "SheetStyle", std::to_string( sheetStyle ) );
    m_sheetIndex = m_records.Add( p );
}

void SCH_EXPORTER::AddTextRecord( const EDA_TEXT* aText, int aOwnerIndex, int aOwnerPartId,
                                  int aIndexInSheet, bool aIsNotAccessible, bool aForceHidden )
{
    if( !aText )
        return;

    PROPS p;
    AddProp( p, "RECORD", "4" );

    if( aOwnerIndex >= 0 )
        AddProp( p, "OwnerIndex", std::to_string( aOwnerIndex ) );

    AddProp( p, "OwnerPartId", std::to_string( aOwnerPartId ) );

    if( aIndexInSheet >= 0 )
        AddProp( p, "IndexInSheet", std::to_string( aIndexInSheet ) );

    if( aIsNotAccessible )
        AddProp( p, "IsNotAccesible", "T" );

    AddCoord( p, "Location.X", "Location.Y", aText->GetTextPos().x, aText->GetTextPos().y );
    AddProp( p, "Color", "8388608" );
    AddProp( p, "FontID", "1" );
    AddProp( p, "Orientation", std::to_string( AltiumTextOrientation( aText ) ) );
    AddProp( p, "Justification", std::to_string( AltiumJustification( aText ) ) );
    AddPropW( p, "Text", aText->GetText() );
    AddProp( p, "UniqueID", MakeUid() );

    if( aForceHidden )
        AddProp( p, "IsHidden", "T" );

    m_records.Add( p );
}

void SCH_EXPORTER::AddWire( const SCH_LINE* aLine, bool aBus )
{
    PROPS p;
    AddProp( p, "RECORD", aBus ? "26" : "27" );
    AddProp( p, "IndexInSheet", std::to_string( NextIndexInSheet() ) );
    AddProp( p, "OwnerPartId", "-1" );
    AddProp( p, "LineWidth", std::to_string( AltiumLineWidth( aLine->GetLineWidth() ) ) );
    AddProp( p, "Color", std::to_string( AltiumColor( aLine->GetLineColor() ) ) );
    AddProp( p, "UniqueID", MakeUid() );
    AddProp( p, "LocationCount", "2" );
    AddCoord( p, "X1", "Y1", aLine->GetStartPoint().x, aLine->GetStartPoint().y );
    AddCoord( p, "X2", "Y2", aLine->GetEndPoint().x, aLine->GetEndPoint().y );
    m_records.Add( p );
}

void SCH_EXPORTER::AddGraphicLine( const SCH_LINE* aLine, int aOwnerIndex, int aOwnerPartId )
{
    PROPS p;
    AddProp( p, "RECORD", "13" );

    if( aOwnerIndex >= 0 )
        AddProp( p, "OwnerIndex", std::to_string( aOwnerIndex ) );

    if( aOwnerIndex >= 0 )
        AddProp( p, "IsNotAccesible", "T" );

    AddProp( p, "IndexInSheet", std::to_string( aOwnerIndex >= 0 ? -1 : NextIndexInSheet() ) );
    AddProp( p, "OwnerPartId", std::to_string( aOwnerPartId ) );
    AddCoord( p, "Location.X", "Location.Y", aLine->GetStartPoint().x, aLine->GetStartPoint().y );
    AddCoord( p, "Corner.X", "Corner.Y", aLine->GetEndPoint().x, aLine->GetEndPoint().y );
    AddProp( p, "LineWidth", std::to_string( AltiumLineWidth( aLine->GetLineWidth() ) ) );
    AddProp( p, "Color", std::to_string( AltiumColor( aLine->GetLineColor() ) ) );
    AddProp( p, "UniqueID", MakeUid() );
    m_records.Add( p );
}

void SCH_EXPORTER::AddPolyline( const std::vector<VECTOR2I>& aPoints, int aOwnerIndex,
                                int aOwnerPartId, int aColor, int aWidth, bool aFill,
                                int aFillColor, int aIndexInSheet, bool aIsNotAccessible )
{
    if( aPoints.size() < 2 )
        return;

    PROPS p;
    AddProp( p, "RECORD", aFill ? "7" : "6" );

    if( aOwnerIndex >= 0 )
        AddProp( p, "OwnerIndex", std::to_string( aOwnerIndex ) );

    if( aIsNotAccessible )
        AddProp( p, "IsNotAccesible", "T" );

    AddProp( p, "IndexInSheet", std::to_string( aIndexInSheet ) );
    AddProp( p, "OwnerPartId", std::to_string( aOwnerPartId ) );
    AddProp( p, "LineWidth", std::to_string( AltiumLineWidth( aWidth ) ) );

    if( !aFill )
        AddProp( p, "LineShapeSize", "1" );

    AddProp( p, "Color", std::to_string( aColor ) );

    if( aFill )
    {
        AddProp( p, "AreaColor", std::to_string( aFillColor ) );
        AddProp( p, "IsSolid", "T" );
    }

    AddProp( p, "LocationCount", std::to_string( aPoints.size() ) );
    AddProp( p, "UniqueID", MakeUid() );

    for( size_t i = 0; i < aPoints.size(); ++i )
        AddCoord( p, "X" + std::to_string( i + 1 ), "Y" + std::to_string( i + 1 ),
                  aPoints[i].x, aPoints[i].y );

    m_records.Add( p );
}

void SCH_EXPORTER::AddRectangle( const VECTOR2I& aP1, const VECTOR2I& aP2, int aOwnerIndex,
                                 int aOwnerPartId, int aColor, int aWidth, bool aFill,
                                 int aFillColor, int aIndexInSheet, bool aIsNotAccessible )
{
    PROPS p;
    AddProp( p, "RECORD", "14" );

    if( aOwnerIndex >= 0 )
        AddProp( p, "OwnerIndex", std::to_string( aOwnerIndex ) );

    if( aIsNotAccessible )
        AddProp( p, "IsNotAccesible", "T" );

    AddProp( p, "IndexInSheet", std::to_string( aIndexInSheet ) );
    AddProp( p, "OwnerPartId", std::to_string( aOwnerPartId ) );
    AddCoord( p, "Location.X", "Location.Y", std::min( aP1.x, aP2.x ),
              std::max( aP1.y, aP2.y ) );
    AddCoord( p, "Corner.X", "Corner.Y", std::max( aP1.x, aP2.x ),
              std::min( aP1.y, aP2.y ) );
    AddProp( p, "LineWidth", std::to_string( AltiumLineWidth( aWidth ) ) );
    AddProp( p, "Color", std::to_string( aColor ) );

    if( aFill )
    {
        AddProp( p, "AreaColor", std::to_string( aFillColor ) );
        AddProp( p, "IsSolid", "T" );
    }

    AddProp( p, "UniqueID", MakeUid() );
    m_records.Add( p );
}

void SCH_EXPORTER::AddArc( const VECTOR2I& aCenter, int aRadius, double aStartAngle,
                           double aEndAngle, int aOwnerIndex, int aOwnerPartId, int aColor,
                           int aWidth, int aIndexInSheet, bool aIsNotAccessible )
{
    PROPS p;
    AddProp( p, "RECORD", "12" );

    if( aOwnerIndex >= 0 )
        AddProp( p, "OwnerIndex", std::to_string( aOwnerIndex ) );

    if( aIsNotAccessible )
        AddProp( p, "IsNotAccesible", "T" );

    AddProp( p, "IndexInSheet", std::to_string( aIndexInSheet ) );
    AddProp( p, "OwnerPartId", std::to_string( aOwnerPartId ) );
    AddCoord( p, "Location.X", "Location.Y", aCenter.x, aCenter.y );
    AddDistance( p, "Radius", aRadius );
    AddProp( p, "LineWidth", std::to_string( AltiumLineWidth( aWidth ) ) );

    if( aStartAngle != 0.0 )
        AddProp( p, "StartAngle", FormatAngle( aStartAngle ) );

    AddProp( p, "EndAngle", FormatAngle( aEndAngle ) );
    AddProp( p, "Color", std::to_string( aColor ) );
    AddProp( p, "UniqueID", MakeUid() );
    m_records.Add( p );
}

void SCH_EXPORTER::AddJunction( const SCH_JUNCTION* aJunction )
{
    PROPS p;
    AddProp( p, "RECORD", "29" );
    AddProp( p, "IndexInSheet", std::to_string( NextIndexInSheet() ) );
    AddProp( p, "OwnerPartId", "-1" );
    AddCoord( p, "Location.X", "Location.Y", aJunction->GetPosition().x,
              aJunction->GetPosition().y );
    AddProp( p, "Color", "128" );
    AddProp( p, "UniqueID", MakeUid() );
    m_records.Add( p );
}

void SCH_EXPORTER::AddNoConnect( const SCH_NO_CONNECT* aNoConnect )
{
    PROPS p;
    AddProp( p, "RECORD", "22" );
    AddProp( p, "IndexInSheet", std::to_string( NextIndexInSheet() ) );
    AddProp( p, "OwnerPartId", "-1" );
    AddCoord( p, "Location.X", "Location.Y", aNoConnect->GetPosition().x,
              aNoConnect->GetPosition().y );
    AddProp( p, "Color", "255" );
    AddProp( p, "Orientation", "1" );
    AddProp( p, "Symbol", "Thin Cross" );
    AddProp( p, "IsActive", "T" );
    AddProp( p, "SuppressAll", "T" );
    AddProp( p, "UniqueID", MakeUid() );
    m_records.Add( p );
}

void SCH_EXPORTER::AddLabel( const SCH_LABEL_BASE* aLabel )
{
    bool isGlobal = aLabel->Type() == SCH_GLOBAL_LABEL_T;
    bool isHier = aLabel->Type() == SCH_HIER_LABEL_T;

    PROPS p;
    AddProp( p, "RECORD", ( isGlobal || isHier ) ? "18" : "25" );
    AddProp( p, "IndexInSheet", std::to_string( NextIndexInSheet() ) );
    AddProp( p, "OwnerPartId", "-1" );
    AddCoord( p, "Location.X", "Location.Y", aLabel->GetPosition().x,
              aLabel->GetPosition().y );
    AddProp( p, "Color", "8388608" );
    AddProp( p, "FontID", "1" );
    AddProp( p, "Orientation", std::to_string( AltiumTextOrientation( aLabel ) ) );
    AddProp( p, "Justification", std::to_string( AltiumJustification( aLabel ) ) );
    AddPropW( p, "Text", aLabel->GetText() );
    AddProp( p, "UniqueID", MakeUid() );

    if( isGlobal || isHier )
    {
        AddProp( p, "Style", "0" );
        AddProp( p, "IOTYPE", isGlobal ? "3" : "2" );
        AddProp( p, "Alignment", "0" );
        AddProp( p, "Width", "0" );
        AddProp( p, "Height", "0" );
        AddProp( p, "AreaColor", "11599871" );
        AddProp( p, "TextColor", "8388608" );
        AddProp( p, "TextFontID", "1" );
        AddPropW( p, "Name", aLabel->GetText() );
    }

    m_records.Add( p );
}

void SCH_EXPORTER::AddTextBox( const SCH_TEXTBOX* aTextBox )
{
    PROPS p;
    AddProp( p, "RECORD", "28" );
    AddProp( p, "IndexInSheet", std::to_string( NextIndexInSheet() ) );
    AddProp( p, "OwnerPartId", "-1" );

    VECTOR2I pos = aTextBox->GetPosition();
    VECTOR2I end = aTextBox->GetEnd();
    AddCoord( p, "Location.X", "Location.Y", std::min( pos.x, end.x ),
              std::max( pos.y, end.y ) );
    AddCoord( p, "Corner.X", "Corner.Y", std::max( pos.x, end.x ),
              std::min( pos.y, end.y ) );
    AddProp( p, "Color", "8388608" );
    AddProp( p, "FontID", "1" );
    AddProp( p, "BorderOn", "T" );
    AddPropW( p, "Text", aTextBox->GetText() );
    AddProp( p, "UniqueID", MakeUid() );
    m_records.Add( p );
}

void SCH_EXPORTER::AddBusEntry( const SCH_BUS_ENTRY_BASE* aEntry )
{
    PROPS p;
    AddProp( p, "RECORD", "37" );
    AddProp( p, "IndexInSheet", std::to_string( NextIndexInSheet() ) );
    AddProp( p, "OwnerPartId", "-1" );
    AddCoord( p, "Location.X", "Location.Y", aEntry->GetPosition().x,
              aEntry->GetPosition().y );
    VECTOR2I end = aEntry->GetEnd();
    AddCoord( p, "Corner.X", "Corner.Y", end.x, end.y );
    AddProp( p, "Color", "128" );
    AddProp( p, "UniqueID", MakeUid() );
    m_records.Add( p );
}

void SCH_EXPORTER::AddSheetSymbol( const SCH_SHEET* aSheet )
{
    PROPS p;
    AddProp( p, "RECORD", "15" );
    AddProp( p, "IndexInSheet", std::to_string( NextIndexInSheet() ) );
    AddProp( p, "OwnerPartId", "-1" );
    AddCoord( p, "Location.X", "Location.Y", aSheet->GetPosition().x,
              aSheet->GetPosition().y );
    AddDistance( p, "XSIZE", aSheet->GetSize().x );
    AddDistance( p, "YSIZE", aSheet->GetSize().y );
    AddProp( p, "SymbolType", "Normal" );
    AddProp( p, "Color", "128" );
    AddProp( p, "AreaColor", "11599871" );
    AddProp( p, "UniqueID", MakeUid() );
    int sheetIndex = m_records.Add( p );

    // Sheet name and file name labels.
    const SCH_FIELD* nameField = aSheet->GetField( FIELD_T::SHEET_NAME );

    if( nameField )
    {
        PROPS n;
        AddProp( n, "RECORD", "32" );
        AddProp( n, "OwnerIndex", std::to_string( sheetIndex ) );
        AddProp( n, "IndexInSheet", "-1" );
        AddProp( n, "OwnerPartId", "-1" );
        AddCoord( n, "Location.X", "Location.Y", nameField->GetPosition().x,
                  nameField->GetPosition().y );
        AddProp( n, "Color", "8388608" );
        AddProp( n, "FontID", "1" );
        AddPropW( n, "Text", nameField->GetText() );
        AddProp( n, "UniqueID", MakeUid() );
        m_records.Add( n );
    }

    const SCH_FIELD* fileField = aSheet->GetField( FIELD_T::SHEET_FILENAME );

    if( fileField )
    {
        PROPS f;
        AddProp( f, "RECORD", "33" );
        AddProp( f, "OwnerIndex", std::to_string( sheetIndex ) );
        AddProp( f, "IndexInSheet", "-1" );
        AddProp( f, "OwnerPartId", "-1" );
        AddCoord( f, "Location.X", "Location.Y", fileField->GetPosition().x,
                  fileField->GetPosition().y );
        AddProp( f, "Color", "8388608" );
        AddProp( f, "FontID", "1" );
        AddPropW( f, "Text", fileField->GetText() );
        AddProp( f, "UniqueID", MakeUid() );
        m_records.Add( f );
    }

    for( const SCH_SHEET_PIN* pin : aSheet->GetPins() )
    {
        PROPS e;
        AddProp( e, "RECORD", "16" );
        AddProp( e, "OwnerIndex", std::to_string( sheetIndex ) );
        AddProp( e, "IndexInSheet", "-1" );
        AddProp( e, "OwnerPartId", "-1" );
        AddProp( e, "DistanceFromTop", "0" );
        AddProp( e, "Side", "0" );
        AddProp( e, "IOType", "2" );
        AddProp( e, "Color", "128" );
        AddPropW( e, "Name", pin->GetText() );
        AddProp( e, "UniqueID", MakeUid() );
        m_records.Add( e );
    }
}

void SCH_EXPORTER::AddSymbol( const SCH_SYMBOL* aSymbol )
{
    const LIB_SYMBOL* lib = aSymbol->GetLibSymbolRef().get();
    int unit = std::max( 1, aSymbol->GetUnit() );
    int unitCount = lib ? std::max( 1, lib->GetUnitCount() ) : 1;
    int orientation = aSymbol->GetOrientation();
    int rotation = ( ( orientation - SYM_ORIENT_0 ) & 0x03 );
    bool mirrored = ( orientation & SYM_MIRROR_Y ) != 0;

    PROPS p;
    AddProp( p, "RECORD", "1" );
    wxString libReference = wxString::FromUTF8( aSymbol->GetLibId().GetLibItemName().c_str() );

    if( libReference.IsEmpty() )
        libReference = wxS( "U" );

    AddPropW( p, "LibReference", libReference );
    AddProp( p, "PartCount", std::to_string( unitCount + 1 ) );
    AddProp( p, "DisplayModeCount", "1" );
    AddProp( p, "IndexInSheet", std::to_string( NextIndexInSheet() ) );
    AddProp( p, "OwnerPartId", "-1" );
    AddCoord( p, "Location.X", "Location.Y", aSymbol->GetPosition().x,
              aSymbol->GetPosition().y );
    AddProp( p, "Orientation", std::to_string( rotation ) );
    AddProp( p, "CurrentPartId", std::to_string( unit ) );

    if( mirrored )
        AddProp( p, "IsMirrored", "T" );

    AddProp( p, "LibraryPath", "*" );
    AddPropW( p, "SourceLibraryName", wxString::FromUTF8( aSymbol->GetLibId().GetLibNickname().c_str() ) );
    AddProp( p, "TargetFileName", "*" );
    AddProp( p, "UniqueID", MakeUid() );
    AddProp( p, "AreaColor", "11599871" );
    AddProp( p, "Color", "128" );
    AddProp( p, "PartIDLocked", "T" );
    AddProp( p, "NotUseDBTableName", "T" );
    AddPropW( p, "DesignItemId", libReference );
    AddProp( p, "AllPinCount", std::to_string( aSymbol->GetPins().size() ) );
    int componentIndex = m_records.Add( p );

    AddPins( aSymbol, componentIndex );
    AddSymbolGraphics( aSymbol, componentIndex );
    AddSymbolFields( aSymbol, componentIndex );
    AddImplementation( aSymbol, componentIndex );
}

void SCH_EXPORTER::AddPins( const SCH_SYMBOL* aSymbol, int aComponentIndex )
{
    std::vector<SCH_PIN*> pins = aSymbol->GetPins();

    for( SCH_PIN* pin : pins )
        AddPinRecord( aSymbol, pin, aComponentIndex );
}

void SCH_EXPORTER::AddPinRecord( const SCH_SYMBOL* aSymbol, const SCH_PIN* aPin,
                                 int aComponentIndex )
{
    VECTOR2I connection = aPin->GetPosition();
    int length = aPin->GetLength();
    PIN_ORIENTATION orientation = aPin->PinDrawOrient( aSymbol->GetTransform() );
    VECTOR2I bodyEnd = connection;

    switch( orientation )
    {
    case PIN_ORIENTATION::PIN_RIGHT: bodyEnd.x += length; break;
    case PIN_ORIENTATION::PIN_LEFT:  bodyEnd.x -= length; break;
    case PIN_ORIENTATION::PIN_UP:    bodyEnd.y -= length; break;
    case PIN_ORIENTATION::PIN_DOWN:  bodyEnd.y += length; break;
    default: break;
    }

    double cx = AltX( connection.x );
    double cy = AltY( connection.y );
    double bx = AltX( bodyEnd.x );
    double by = AltY( bodyEnd.y );

    int altOrientation = 0;

    if( std::abs( cx - bx ) >= std::abs( cy - by ) )
        altOrientation = ( cx > bx ) ? 0 : 2;
    else
        altOrientation = ( cy > by ) ? 1 : 3;

    int pinPart = aPin->GetUnit() > 0 ? aPin->GetUnit() : 1;
    int conglomerate = altOrientation | 0x20;

    if( !aPin->IsVisible() )
        conglomerate |= 0x04;

    if( aPin->GetNameTextSize() > 0 )
        conglomerate |= 0x08;

    if( aPin->GetNumberTextSize() > 0 )
        conglomerate |= 0x10;

    PROPS p;
    AddProp( p, "RECORD", "2" );
    AddProp( p, "OwnerIndex", std::to_string( aComponentIndex ) );
    AddProp( p, "OwnerPartId", std::to_string( pinPart ) );
    AddProp( p, "OwnerPartDisplayMode", "0" );
    AddProp( p, "FormalType", "1" );
    AddProp( p, "Electrical", std::to_string( AltiumPinElectrical( aPin ) ) );
    AddProp( p, "PinConglomerate", std::to_string( conglomerate ) );
    AddProp( p, "PinLength", std::to_string( static_cast<int>( std::llround(
                                     schIUScale.IUTomm( length ) / 0.254 ) ) ) );
    AddCoord( p, "Location.X", "Location.Y", bodyEnd.x, bodyEnd.y );
    AddProp( p, "Color", "128" );
    AddPropW( p, "Name", aPin->GetName() );
    AddPropW( p, "Designator", aPin->GetNumber() );
    AddProp( p, "UniqueID", MakeUid() );
    m_records.Add( p );

    // A hidden parameter used by Altium to keep a stable pin identity.
    PROPS id;
    AddProp( id, "RECORD", "41" );
    AddProp( id, "OwnerIndex", std::to_string( m_records.size() - 1 ) );
    AddProp( id, "IndexInSheet", "-1" );
    AddProp( id, "OwnerPartId", "-1" );
    AddCoord( id, "Location.X", "Location.Y", bodyEnd.x, bodyEnd.y );
    AddProp( id, "Color", "8388608" );
    AddProp( id, "FontID", "1" );
    AddProp( id, "IsHidden", "T" );
    AddPropW( id, "Text", wxString::FromUTF8( MakeUid().c_str() ) );
    AddProp( id, "Name", "PinUniqueId" );
    AddProp( id, "UniqueID", MakeUid() );
    m_records.Add( id );
}

void SCH_EXPORTER::AddSymbolGraphics( const SCH_SYMBOL* aSymbol, int aComponentIndex )
{
    const LIB_SYMBOL* lib = aSymbol->GetLibSymbolRef().get();

    if( !lib )
        return;

    int unit = std::max( 1, aSymbol->GetUnit() );
    int bodyStyle = aSymbol->GetBodyStyle();
    TRANSFORM transform = aSymbol->GetTransform();
    VECTOR2I symbolPos = aSymbol->GetPosition();

    auto toSheet = [&]( const VECTOR2I& aLocal ) -> VECTOR2I
    {
        return transform.TransformCoordinate( aLocal ) + symbolPos;
    };

    for( const SCH_ITEM& item : lib->GetDrawItems() )
    {
        if( item.Type() == SCH_PIN_T || item.Type() == SCH_FIELD_T )
            continue;

        int itemUnit = item.GetUnit();
        int itemBody = item.GetBodyStyle();

        if( itemUnit != 0 && itemUnit != unit )
            continue;

        if( itemBody != 0 && itemBody != bodyStyle )
            continue;

        const int unitCount = std::max( 1, lib->GetUnitCount() );
        const int firstPart = ( itemUnit > 0 ) ? itemUnit : 1;
        const int lastPart = ( itemUnit > 0 ) ? itemUnit : unitCount;

        for( int part = firstPart; part <= lastPart; ++part )
        {
        int ownerPart = part;

        switch( item.Type() )
        {
        case SCH_LINE_T:
        {
            const SCH_LINE* line = static_cast<const SCH_LINE*>( &item );
            PROPS p;
            AddProp( p, "RECORD", "13" );
            AddProp( p, "OwnerIndex", std::to_string( aComponentIndex ) );
            AddProp( p, "IsNotAccesible", "T" );
            AddProp( p, "IndexInSheet", "-1" );
            AddProp( p, "OwnerPartId", std::to_string( ownerPart ) );
            VECTOR2I s = toSheet( line->GetStartPoint() );
            VECTOR2I e = toSheet( line->GetEndPoint() );
            AddCoord( p, "Location.X", "Location.Y", s.x, s.y );
            AddCoord( p, "Corner.X", "Corner.Y", e.x, e.y );
            AddProp( p, "LineWidth", std::to_string( AltiumLineWidth( line->GetLineWidth() ) ) );
            AddProp( p, "Color", std::to_string( AltiumColor( line->GetLineColor() ) ) );
            AddProp( p, "UniqueID", MakeUid() );
            m_records.Add( p );
            break;
        }

        case SCH_SHAPE_T:
        {
            const SCH_SHAPE* shape = static_cast<const SCH_SHAPE*>( &item );
            int color = AltiumShapeStrokeColor( shape->GetStroke().GetColor() );
            int width = shape->GetStroke().GetWidth();
            bool fill = shape->GetFillMode() != FILL_T::NO_FILL;
            int fillColor = AltiumShapeFillColor( shape->GetFillColor(), shape->GetFillMode(),
                                                 color );

            switch( shape->GetShape() )
            {
            case SHAPE_T::SEGMENT:
            case SHAPE_T::RECTANGLE:
            {
                VECTOR2I s = toSheet( shape->GetStart() );
                VECTOR2I e = toSheet( shape->GetEnd() );
                AddRectangle( s, e, aComponentIndex, ownerPart, color, width, fill, fillColor,
                              -1, true );
                break;
            }

            case SHAPE_T::CIRCLE:
            {
                VECTOR2I c = toSheet( shape->GetCenter() );
                AddArc( c, shape->GetRadius(), 0.0, 360.0, aComponentIndex, ownerPart, color,
                        width, -1, true );
                break;
            }

            case SHAPE_T::ARC:
            {
                VECTOR2I c = toSheet( shape->GetCenter() );
                VECTOR2I s = toSheet( shape->GetStart() );
                VECTOR2I e = toSheet( shape->GetEnd() );
                double sx = AltX( s.x ) - AltX( c.x );
                double sy = AltY( s.y ) - AltY( c.y );
                double ex = AltX( e.x ) - AltX( c.x );
                double ey = AltY( e.y ) - AltY( c.y );
                double start = std::atan2( sy, sx ) * 180.0 / M_PI;
                double end = std::atan2( ey, ex ) * 180.0 / M_PI;
                start = std::fmod( start + 360.0, 360.0 );
                end = std::fmod( end + 360.0, 360.0 );
                AddArc( c, shape->GetRadius(), end, start, aComponentIndex, ownerPart, color,
                        width, -1, true );
                break;
            }

            case SHAPE_T::POLY:
            {
                const SHAPE_POLY_SET& ps = shape->GetPolyShape();

                for( int oi = 0; oi < ps.OutlineCount(); ++oi )
                {
                    const SHAPE_LINE_CHAIN& chain = ps.COutline( oi );
                    std::vector<VECTOR2I> pts;

                    for( int ii = 0; ii < chain.PointCount(); ++ii )
                        pts.push_back( toSheet( chain.CPoint( ii ) ) );

                    AddPolyline( pts, aComponentIndex, ownerPart, color, width, fill, fillColor,
                                 -1, true );
                }

                break;
            }

            case SHAPE_T::BEZIER:
            {
                std::vector<VECTOR2I> pts;

                for( const VECTOR2I& pt : shape->GetBezierPoints() )
                    pts.push_back( toSheet( pt ) );

                AddPolyline( pts, aComponentIndex, ownerPart, color, width, false, fillColor,
                             -1, true );
                break;
            }

            default:
                break;
            }

            break;
        }

        case SCH_TEXT_T:
        {
            const SCH_TEXT* text = static_cast<const SCH_TEXT*>( &item );
            PROPS p;
            AddProp( p, "RECORD", "4" );
            AddProp( p, "OwnerIndex", std::to_string( aComponentIndex ) );
            AddProp( p, "IsNotAccesible", "T" );
            AddProp( p, "IndexInSheet", "-1" );
            AddProp( p, "OwnerPartId", std::to_string( ownerPart ) );
            VECTOR2I pos = toSheet( text->GetTextPos() );
            AddCoord( p, "Location.X", "Location.Y", pos.x, pos.y );
            AddProp( p, "Color", "8388608" );
            AddProp( p, "FontID", "1" );
            AddProp( p, "Orientation", std::to_string( AltiumTextOrientation( text ) ) );
            AddProp( p, "Justification", std::to_string( AltiumJustification( text ) ) );
            AddPropW( p, "Text", text->GetText() );
            AddProp( p, "UniqueID", MakeUid() );
            m_records.Add( p );
            break;
        }

        default:
            break;
        }
        }
    }
}

void SCH_EXPORTER::AddFieldRecord( const SCH_SYMBOL* aSymbol, const SCH_FIELD* aField,
                                   int aComponentIndex, bool aIsReference )
{
    PROPS p;
    AddProp( p, "RECORD", aIsReference ? "34" : "41" );
    AddProp( p, "OwnerIndex", std::to_string( aComponentIndex ) );
    AddProp( p, "IndexInSheet", "-1" );
    AddProp( p, "OwnerPartId", "-1" );
    AddCoord( p, "Location.X", "Location.Y", aField->GetPosition().x,
              aField->GetPosition().y );
    AddProp( p, "Color", "8388608" );
    AddProp( p, "FontID", aIsReference ? "2" : "1" );
    AddPropW( p, "Text", aField->GetText() );
    AddPropW( p, "Name", aIsReference ? wxString( wxS( "Designator" ) )
                                      : ( aField->GetCanonicalName() == wxS( "Value" )
                                                  ? wxString( wxS( "Comment" ) )
                                                  : aField->GetName() ) );
    AddProp( p, "Orientation", std::to_string( AltiumTextOrientation( aField ) ) );
    AddProp( p, "Justification", std::to_string( AltiumJustification( aField ) ) );
    AddProp( p, "UniqueID", MakeUid() );

    if( aIsReference )
        AddProp( p, "ReadOnlyState", "1" );

    if( !aField->IsVisible() )
        AddProp( p, "IsHidden", "T" );

    m_records.Add( p );
}

void SCH_EXPORTER::AddSymbolFields( const SCH_SYMBOL* aSymbol, int aComponentIndex )
{
    for( const SCH_FIELD& field : aSymbol->GetFields() )
    {
        bool isReference = ( field.GetId() == FIELD_T::REFERENCE );
        AddFieldRecord( aSymbol, &field, aComponentIndex, isReference );
    }
}

void SCH_EXPORTER::AddImplementation( const SCH_SYMBOL* aSymbol, int aComponentIndex )
{
    const SCH_FIELD* footprint = aSymbol->GetField( FIELD_T::FOOTPRINT );
    wxString footprintName = footprint ? footprint->GetText() : wxString();

    if( footprintName.IsEmpty() )
        return;

    PROPS list;
    AddProp( list, "RECORD", "44" );
    AddProp( list, "OwnerIndex", std::to_string( aComponentIndex ) );
    AddProp( list, "IndexInSheet", "-1" );
    int listIndex = m_records.Add( list );

    PROPS impl;
    AddProp( impl, "RECORD", "45" );
    AddProp( impl, "OwnerIndex", std::to_string( listIndex ) );
    AddProp( impl, "IndexInSheet", "-1" );
    AddProp( impl, "UseComponentLibrary", "T" );
    AddPropW( impl, "ModelName", footprintName );
    AddProp( impl, "ModelType", "PCBLIB" );
    AddProp( impl, "DatafileCount", "1" );
    AddPropW( impl, "ModelDatafileEntity0", footprintName );
    AddProp( impl, "ModelDatafileKind0", "PCBLib" );
    AddProp( impl, "DatalinksLocked", "T" );
    AddProp( impl, "DatabaseDatalinksLocked", "T" );
    AddProp( impl, "IntegratedModel", "T" );
    AddProp( impl, "DatabaseModel", "T" );
    AddProp( impl, "UniqueID", MakeUid() );
    m_records.Add( impl );

    PROPS p46;
    AddProp( p46, "RECORD", "46" );
    AddProp( p46, "OwnerIndex", std::to_string( listIndex ) );
    m_records.Add( p46 );

    PROPS p48;
    AddProp( p48, "RECORD", "48" );
    AddProp( p48, "OwnerIndex", std::to_string( listIndex ) );
    m_records.Add( p48 );
}

void SCH_EXPORTER::Build()
{
    if( !m_screen )
        return;

    g_pageHeightIU = m_screen->GetPageSettings().GetHeightIU( schIUScale.IU_PER_MILS );

    AddSheetRecord();

    // Document-level parameters, matching the sheet title block fields Altium expects.
    const TITLE_BLOCK& title = m_screen->GetTitleBlock();
    AddTopLevelParameter( wxS( "Title" ), title.GetTitle(), wxS( "Title" ), true );
    AddTopLevelParameter( wxS( "Date" ), title.GetDate(), wxS( "Date" ), true );
    AddTopLevelParameter( wxS( "Revision" ), title.GetRevision(), wxS( "Revision" ), true );
    AddTopLevelParameter( wxS( "Company" ), title.GetCompany(), wxS( "Company" ), true );
    AddTopLevelParameter( wxS( "Comment1" ), title.GetComment( 0 ), wxS( "Comment1" ), true );
    AddTopLevelParameter( wxS( "Comment2" ), title.GetComment( 1 ), wxS( "Comment2" ), true );
    AddTopLevelParameter( wxS( "Comment3" ), title.GetComment( 2 ), wxS( "Comment3" ), true );
    AddTopLevelParameter( wxS( "Comment4" ), title.GetComment( 3 ), wxS( "Comment4" ), true );

    for( SCH_ITEM* item : m_screen->Items() )
    {
        switch( item->Type() )
        {
        case SCH_SYMBOL_T:
            AddSymbol( static_cast<const SCH_SYMBOL*>( item ) );
            break;

        case SCH_LINE_T:
        {
            const SCH_LINE* line = static_cast<const SCH_LINE*>( item );

            if( line->GetLayer() == LAYER_WIRE )
                AddWire( line, false );
            else if( line->GetLayer() == LAYER_BUS )
                AddWire( line, true );
            else
                AddGraphicLine( line, -1, -1 );

            break;
        }

        case SCH_SHAPE_T:
        {
            const SCH_SHAPE* shape = static_cast<const SCH_SHAPE*>( item );
            int color = AltiumShapeStrokeColor( shape->GetStroke().GetColor() );
            int width = shape->GetStroke().GetWidth();
            bool fill = shape->GetFillMode() != FILL_T::NO_FILL;
            int fillColor = AltiumShapeFillColor( shape->GetFillColor(), shape->GetFillMode(),
                                                 color );

            switch( shape->GetShape() )
            {
            case SHAPE_T::SEGMENT:
            {
                std::vector<VECTOR2I> pts = { shape->GetStart(), shape->GetEnd() };
                AddPolyline( pts, -1, -1, color, width, false, fillColor,
                             NextIndexInSheet(), false );
                break;
            }

            case SHAPE_T::RECTANGLE:
                AddRectangle( shape->GetStart(), shape->GetEnd(), -1, -1, color, width, fill,
                              fillColor, NextIndexInSheet(), false );
                break;

            case SHAPE_T::CIRCLE:
                AddArc( shape->GetCenter(), shape->GetRadius(), 0.0, 360.0, -1, -1, color,
                        width, NextIndexInSheet(), false );
                break;

            case SHAPE_T::ARC:
            {
                VECTOR2I c = shape->GetCenter();
                VECTOR2I s = shape->GetStart();
                VECTOR2I e = shape->GetEnd();
                double sx = AltX( s.x ) - AltX( c.x );
                double sy = AltY( s.y ) - AltY( c.y );
                double ex = AltX( e.x ) - AltX( c.x );
                double ey = AltY( e.y ) - AltY( c.y );
                double start = std::atan2( sy, sx ) * 180.0 / M_PI;
                double end = std::atan2( ey, ex ) * 180.0 / M_PI;
                start = std::fmod( start + 360.0, 360.0 );
                end = std::fmod( end + 360.0, 360.0 );
                AddArc( c, shape->GetRadius(), end, start, -1, -1, color, width,
                        NextIndexInSheet(), false );
                break;
            }

            case SHAPE_T::POLY:
            {
                const SHAPE_POLY_SET& ps = shape->GetPolyShape();

                for( int oi = 0; oi < ps.OutlineCount(); ++oi )
                {
                    const SHAPE_LINE_CHAIN& chain = ps.COutline( oi );
                    std::vector<VECTOR2I> pts;

                    for( int ii = 0; ii < chain.PointCount(); ++ii )
                        pts.push_back( chain.CPoint( ii ) );

                    AddPolyline( pts, -1, -1, color, width, fill, fillColor,
                                 NextIndexInSheet(), false );
                }

                break;
            }

            case SHAPE_T::BEZIER:
            {
                std::vector<VECTOR2I> pts;

                for( const VECTOR2I& pt : shape->GetBezierPoints() )
                    pts.push_back( pt );

                AddPolyline( pts, -1, -1, color, width, false, fillColor,
                             NextIndexInSheet(), false );
                break;
            }

            default:
                break;
            }

            break;
        }

        case SCH_JUNCTION_T:
            AddJunction( static_cast<const SCH_JUNCTION*>( item ) );
            break;

        case SCH_NO_CONNECT_T:
            AddNoConnect( static_cast<const SCH_NO_CONNECT*>( item ) );
            break;

        case SCH_LABEL_T:
        case SCH_GLOBAL_LABEL_T:
        case SCH_HIER_LABEL_T:
            AddLabel( static_cast<const SCH_LABEL_BASE*>( item ) );
            break;

        case SCH_TEXT_T:
            AddTextRecord( static_cast<const SCH_TEXT*>( item ), -1, -1, NextIndexInSheet(),
                           false, false );
            break;

        case SCH_TEXTBOX_T:
            AddTextBox( static_cast<const SCH_TEXTBOX*>( item ) );
            break;

        case SCH_BUS_WIRE_ENTRY_T:
        case SCH_BUS_BUS_ENTRY_T:
            AddBusEntry( static_cast<const SCH_BUS_ENTRY_BASE*>( item ) );
            break;

        case SCH_SHEET_T:
            AddSheetSymbol( static_cast<const SCH_SHEET*>( item ) );
            break;

        default:
            break;
        }
    }
}

bool SCH_EXPORTER::Write( const wxString& aPath, ALTIUM_SCH_FORMAT aFormat, wxString* aError )
{
    if( !m_screen || m_records.size() == 0 )
    {
        if( aError )
            *aError = "No schematic records to export";
        return false;
    }

    PROPS header;
    AddProp( header, "HEADER", "Protel for Windows - Schematic Capture Binary File Version 5.0" );
    AddProp( header, "Weight", std::to_string( m_records.size() ) );
    AddProp( header, "MinorVersion", "13" );
    AddProp( header, "UniqueID", MakeUid() );

    if( aFormat == ALTIUM_SCH_FORMAT::ASCII )
    {
        PROPS asciiHeader;
        AddProp( asciiHeader, "HEADER",
                 "Protel for Windows - Schematic Capture Ascii File Version 5.0" );
        AddProp( asciiHeader, "Weight", std::to_string( m_records.size() ) );
        AddProp( asciiHeader, "MinorVersion", "13" );
        AddProp( asciiHeader, "UniqueID", MakeUid() );
        WriteAscii( aPath, asciiHeader, m_records.Records() );
        return true;
    }

    if( aFormat == ALTIUM_SCH_FORMAT::BINARY_4 )
    {
        PROPS legacyHeader;
        AddProp( legacyHeader, "HEADER",
                 "Protel for Windows - Schematic Capture Binary File Version 1.2 - 2.0" );
        AddProp( legacyHeader, "Weight", std::to_string( m_records.size() ) );
        std::vector<uint8_t> stream = MakeBinaryStream( legacyHeader, m_records.Records() );

        wxFile out( aPath, wxFile::write );

        if( !out.IsOpened() )
        {
            if( aError )
                *aError = "Cannot open output file";
            return false;
        }

        out.Write( stream.data(), stream.size() );
        return true;
    }

    ALTIUM_CFB_WRITER cfb;
    cfb.AddStream( "FileHeader", MakeBinaryStream( header, m_records.Records() ) );

    PROPS addProps;
    AddProp( addProps, "HEADER",
             "Protel for Windows - Schematic Capture Binary File Version 5.0" );
    cfb.AddStream( "Additional", MakeBinaryRecord( addProps ) );

    PROPS storageProps;
    AddProp( storageProps, "HEADER", "Icon storage" );
    cfb.AddStream( "Storage", MakeBinaryRecord( storageProps ) );

    if( !cfb.Write( Utf8( aPath ) ) )
    {
        if( aError )
            *aError = "Failed to write Altium SchDoc container";
        return false;
    }

    return true;
}

} // namespace

namespace ALTIUM
{

bool ExportSchDoc( SCH_SCREEN* aScreen, const wxString& aPath, wxString* aError,
                   ALTIUM_SCH_FORMAT aFormat )
{
    if( !aScreen )
    {
        if( aError )
            *aError = "No schematic screen to export";
        return false;
    }

    SCH_EXPORTER exporter( aScreen );
    exporter.Build();
    return exporter.Write( aPath, aFormat, aError );
}

} // namespace ALTIUM
