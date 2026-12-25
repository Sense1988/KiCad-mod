/*
 * This program source code file is part of KiCad, a free EDA CAD application.
 *
 * Copyright The KiCad Developers, see AUTHORS.txt for contributors.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses/>.
 */

#include <filesystem>
#include <memory>

#include <boost/test/unit_test.hpp>
#include <qa_utils/wx_utils/unit_test_utils.h>

#include <richio.h>
#include <sch_io/altium/altium_sch_exporter.h>
#include <sch_io/altium/sch_io_altium.h>
#include <sch_io/kicad_sexpr/sch_io_kicad_sexpr.h>
#include <sch_label.h>
#include <sch_line.h>
#include <sch_screen.h>
#include <sch_sheet.h>
#include <sch_symbol.h>
#include <schematic.h>
#include <settings/settings_manager.h>
#include <wx/filefn.h>

BOOST_AUTO_TEST_SUITE( AltiumSchExport )

BOOST_AUTO_TEST_CASE( SchDocRoundTrip )
{
    SETTINGS_MANAGER settings;
    settings.LoadProject( "" );

    SCHEMATIC schematic( &settings.Prj() );
    schematic.Reset();

    SCH_IO_KICAD_SEXPR kicadIo;
    wxString src = wxString::FromUTF8(
            ( KI_TEST::GetEeschemaTestDataDir() + "issue12814_2.kicad_sch" ).c_str() );

    SCH_SHEET* root = nullptr;
    BOOST_REQUIRE_NO_THROW( root = kicadIo.LoadSchematicFile( src, &schematic ) );
    BOOST_REQUIRE( root );
    BOOST_REQUIRE( root->GetScreen() );

    int origSymbols = 0;
    int origWires = 0;
    int origLabels = 0;

    for( SCH_ITEM* item : root->GetScreen()->Items() )
    {
        switch( item->Type() )
        {
        case SCH_SYMBOL_T: origSymbols++; break;
        case SCH_LINE_T:
            if( item->GetLayer() == LAYER_WIRE )
                origWires++;
            break;
        case SCH_LABEL_T:
        case SCH_GLOBAL_LABEL_T:
        case SCH_HIER_LABEL_T:
            origLabels++;
            break;
        default: break;
        }
    }

    BOOST_REQUIRE( origSymbols > 0 );
    BOOST_REQUIRE( origWires > 0 );

    std::filesystem::path outPath =
            std::filesystem::temp_directory_path() / "kicad_altium_export_test.SchDoc";
    wxString out = wxString::FromUTF8( outPath.string().c_str() );
    wxString err;

    BOOST_REQUIRE_MESSAGE( ALTIUM::ExportSchDoc( root->GetScreen(), out, &err ), err.ToStdString() );
    BOOST_REQUIRE( wxFileExists( out ) );

    SCHEMATIC importedSchematic( &settings.Prj() );
    importedSchematic.Reset();

    SCH_IO_ALTIUM altiumIo;
    SCH_SHEET* importedRoot = nullptr;
    BOOST_REQUIRE_NO_THROW( importedRoot = altiumIo.LoadSchematicFile( out, &importedSchematic ) );
    BOOST_REQUIRE( importedRoot );
    BOOST_REQUIRE( importedRoot->GetScreen() );

    int importedSymbols = 0;
    int importedWires = 0;
    int importedLabels = 0;

    for( SCH_ITEM* item : importedRoot->GetScreen()->Items() )
    {
        switch( item->Type() )
        {
        case SCH_SYMBOL_T: importedSymbols++; break;
        case SCH_LINE_T:
            if( item->GetLayer() == LAYER_WIRE )
                importedWires++;
            break;
        case SCH_LABEL_T:
            importedLabels++;
            break;
        default: break;
        }
    }

    BOOST_CHECK_EQUAL( importedSymbols, origSymbols );
    BOOST_CHECK_EQUAL( importedWires, origWires );
    BOOST_CHECK_EQUAL( importedLabels, origLabels );
}

BOOST_AUTO_TEST_SUITE_END()
