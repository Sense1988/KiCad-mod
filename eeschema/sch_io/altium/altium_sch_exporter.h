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

#ifndef ALTIUM_SCH_EXPORTER_H
#define ALTIUM_SCH_EXPORTER_H

#include <wx/string.h>

class SCH_SCREEN;

namespace ALTIUM
{

enum class ALTIUM_SCH_FORMAT
{
    BINARY_5,
    ASCII,
    BINARY_4,
    TEMPLATE
};

/**
 * Write a KiCad schematic screen to a native Altium Designer schematic file.
 */
bool ExportSchDoc( SCH_SCREEN* aScreen, const wxString& aPath, wxString* aError = nullptr,
                   ALTIUM_SCH_FORMAT aFormat = ALTIUM_SCH_FORMAT::BINARY_5 );

} // namespace ALTIUM

#endif // ALTIUM_SCH_EXPORTER_H
