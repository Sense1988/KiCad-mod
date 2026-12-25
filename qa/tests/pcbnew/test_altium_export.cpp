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
#include <pcbnew_utils/board_file_utils.h>

#include <board.h>
#include <footprint.h>
#include <pad.h>
#include <pcb_shape.h>
#include <pcb_track.h>
#include <pcb_io/altium/altium_pcb_exporter.h>
#include <pcb_io/altium/pcb_io_altium_designer.h>
#include <wx/filefn.h>

namespace
{

void runPcbRoundTrip( const std::string& aFileName )
{
    std::unique_ptr<BOARD> board =
            KI_TEST::ReadBoardFromFileOrStream( KI_TEST::GetPcbnewTestDataDir() + aFileName );

    BOOST_REQUIRE( board );

    std::filesystem::path outPath =
            std::filesystem::temp_directory_path()
            / ( "kicad_altium_export_test_" + aFileName + ".PcbDoc" );
    wxString out = wxString::FromUTF8( outPath.string().c_str() );
    wxString err;

    BOOST_REQUIRE_MESSAGE( ALTIUM::ExportPcbDoc( board.get(), out, &err ), err.ToStdString() );
    BOOST_REQUIRE( wxFileExists( out ) );

    PCB_IO_ALTIUM_DESIGNER plugin;
    std::unique_ptr<BOARD> imported( new BOARD() );

    BOOST_REQUIRE_NO_THROW( plugin.LoadBoard( out, imported.get(), nullptr ) );

    BOOST_CHECK_EQUAL( imported->Footprints().size(), board->Footprints().size() );
    BOOST_CHECK_EQUAL( imported->GetCopperLayerCount(), board->GetCopperLayerCount() );

    // Netless copper arcs are imported as PCB_SHAPE arcs in board drawings instead of
    // PCB_TRACK objects, so count both representations when comparing with the source.
    size_t importedArcShapes = 0;

    for( const BOARD_ITEM* item : imported->Drawings() )
    {
        if( item->Type() == PCB_SHAPE_T )
        {
            const PCB_SHAPE* shape = static_cast<const PCB_SHAPE*>( item );
            if( shape->GetShape() == SHAPE_T::ARC )
                importedArcShapes++;
        }
    }

    int sourceArcs = 0;
    int importedArcTracks = 0;

    for( const PCB_TRACK* t : board->Tracks() )
    {
        if( t->Type() == PCB_ARC_T )
            sourceArcs++;
    }

    for( const PCB_TRACK* t : imported->Tracks() )
    {
        if( t->Type() == PCB_ARC_T )
            importedArcTracks++;
    }

    BOOST_CHECK_EQUAL( importedArcTracks + importedArcShapes, sourceArcs );

    if( sourceArcs == 0 )
        BOOST_CHECK_EQUAL( imported->Tracks().size(), board->Tracks().size() );

    size_t origPads = 0;
    size_t importedPads = 0;

    for( const FOOTPRINT* fp : board->Footprints() )
        origPads += fp->Pads().size();

    for( const FOOTPRINT* fp : imported->Footprints() )
        importedPads += fp->Pads().size();

    BOOST_CHECK_EQUAL( importedPads, origPads );
}

} // namespace

BOOST_AUTO_TEST_SUITE( AltiumExport )

BOOST_AUTO_TEST_CASE( PcbDocRoundTrip )
{
    runPcbRoundTrip( "issue5567.kicad_pcb" );
}

BOOST_AUTO_TEST_CASE( PcbDocRoundTripTracksArcsVias )
{
    runPcbRoundTrip( "tracks_arcs_vias.kicad_pcb" );
}

BOOST_AUTO_TEST_SUITE_END()
