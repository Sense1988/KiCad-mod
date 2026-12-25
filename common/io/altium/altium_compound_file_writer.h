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

#ifndef ALTIUM_COMPOUND_FILE_WRITER_H
#define ALTIUM_COMPOUND_FILE_WRITER_H

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <wx/string.h>

/**
 * Minimal writer for the Microsoft Compound File Binary (CFB/OLE2) format.
 *
 * Altium's binary schematic and PCB formats are stored in CFB containers.  This writer
 * implements the subset of MS-CFB needed to build those containers: version 3 (512 byte
 * sectors), nested storages, regular FAT streams and the mini-stream used for small streams.
 * Directory entries are kept in valid red-black sibling trees as required by the format.
 */
class ALTIUM_CFB_WRITER
{
public:
    void AddStream( const std::string& aPath, std::vector<uint8_t> aData )
    {
        std::vector<std::string> parts;
        size_t                   start = 0;

        while( start <= aPath.size() )
        {
            size_t slash = aPath.find( '/', start );
            std::string part = aPath.substr( start, slash == std::string::npos ? std::string::npos
                                                                                : slash - start );
            if( !part.empty() )
                parts.push_back( part );
            if( slash == std::string::npos )
                break;
            start = slash + 1;
        }

        if( parts.empty() )
            return;

        NODE* node = &m_root;

        for( size_t ii = 0; ii + 1 < parts.size(); ++ii )
        {
            NODE*& child = node->children[parts[ii]];
            if( !child )
            {
                child = new NODE();
                child->name = ToUtf16( parts[ii] );
                child->isStorage = true;
            }
            else
            {
                child->isStorage = true;
            }
            node = child;
        }

        NODE*& leaf = node->children[parts.back()];
        if( !leaf )
        {
            leaf = new NODE();
            leaf->name = ToUtf16( parts.back() );
        }
        leaf->isStorage = false;
        leaf->data = std::move( aData );
    }

    bool Write( const std::string& aPath )
    {
        try
        {
            return writeImpl( aPath );
        }
        catch( const std::exception& )
        {
            return false;
        }
    }

    std::string GetLastError() const { return m_error; }

private:
    struct NODE
    {
        std::u16string name;
        bool           isStorage = false;
        std::vector<uint8_t> data;
        std::map<std::string, NODE*> children;

        ~NODE()
        {
            for( auto& [key, child] : children )
                delete child;
        }
    };

    struct DIR_ENTRY
    {
        std::u16string name;
        uint8_t        type = 0;              // 1 = storage, 2 = stream, 5 = root
        uint8_t        color = 1;             // 0 = red, 1 = black
        uint32_t       left = 0xFFFFFFFF;
        uint32_t       right = 0xFFFFFFFF;
        uint32_t       child = 0xFFFFFFFF;
        uint32_t       startSector = 0xFFFFFFFE;
        uint64_t       size = 0;
    };

    struct STREAM_DATA
    {
        uint32_t             dirIndex;
        std::vector<uint8_t> data;
        uint32_t             startSector = 0xFFFFFFFE;
        uint32_t             miniStart = 0xFFFFFFFF;
        uint64_t             size = 0;
    };

    static constexpr uint32_t FREE_SECT = 0xFFFFFFFF;
    static constexpr uint32_t END_OF_CHAIN = 0xFFFFFFFE;
    static constexpr uint32_t FAT_SECT = 0xFFFFFFFD;
    static constexpr uint32_t DIF_SECT = 0xFFFFFFFC;
    static constexpr uint32_t MAX_REG_SECT = 0xFFFFFFFA;
    static constexpr uint32_t SECTOR_SIZE = 512;
    static constexpr uint32_t MINI_SECTOR_SIZE = 64;
    static constexpr uint32_t MINI_STREAM_CUTOFF = 4096;
    static constexpr uint32_t NOSTREAM = 0xFFFFFFFF;

    static std::u16string ToUtf16( const std::string& aStr )
    {
        std::u16string out;
        out.reserve( aStr.size() );
        for( unsigned char c : aStr )
            out.push_back( static_cast<char16_t>( c ) );
        return out;
    }

    static uint16_t upperCp( char16_t c )
    {
        if( c >= u'a' && c <= u'z' )
            return static_cast<uint16_t>( c - u'a' + u'A' );
        return static_cast<uint16_t>( c );
    }

    static bool cfLess( const std::u16string& a, const std::u16string& b )
    {
        if( a.size() != b.size() )
            return a.size() < b.size();

        for( size_t ii = 0; ii < a.size(); ++ii )
        {
            uint16_t ca = upperCp( a[ii] );
            uint16_t cb = upperCp( b[ii] );
            if( ca != cb )
                return ca < cb;
        }

        return false;
    }

    void collectNodes( NODE* aNode, std::vector<DIR_ENTRY>& aEntries,
                       std::map<const NODE*, uint32_t>& aIndexMap ) const
    {
        for( auto& [key, child] : aNode->children )
        {
            uint32_t idx = static_cast<uint32_t>( aEntries.size() );
            DIR_ENTRY entry;
            entry.name = child->name;
            entry.type = child->isStorage ? 1 : 2;
            aEntries.push_back( entry );
            aIndexMap[child] = idx;
        }

        for( auto& [key, child] : aNode->children )
        {
            if( child->isStorage )
                collectNodes( child, aEntries, aIndexMap );
        }
    }

    // Insert an index into a red-black tree.  Indices are inserted in key order.
    static void rbInsert( const std::vector<uint32_t>& aOrder, std::vector<DIR_ENTRY>& aTree,
                          uint32_t aGlobalIndex )
    {
        // aTree is a temporary local tree indexed 0..n-1; fields left/right/color used as
        // temporary storage (type/name not needed here).
        struct LOCAL_NODE
        {
            uint32_t globalIndex;
            int32_t  left = -1;
            int32_t  right = -1;
            int32_t  parent = -1;
            bool     red = true;
        };

        std::vector<LOCAL_NODE> nodes;
        nodes.reserve( aOrder.size() );

        auto rotateLeft = [&]( int32_t x )
        {
            int32_t y = nodes[x].right;
            nodes[x].right = nodes[y].left;
            if( nodes[y].left >= 0 )
                nodes[nodes[y].left].parent = x;
            nodes[y].parent = nodes[x].parent;
            if( nodes[x].parent < 0 )
                ; // root handled by caller
            else if( x == nodes[nodes[x].parent].left )
                nodes[nodes[x].parent].left = y;
            else
                nodes[nodes[x].parent].right = y;
            nodes[y].left = x;
            nodes[x].parent = y;
        };

        auto rotateRight = [&]( int32_t x )
        {
            int32_t y = nodes[x].left;
            nodes[x].left = nodes[y].right;
            if( nodes[y].right >= 0 )
                nodes[nodes[y].right].parent = x;
            nodes[y].parent = nodes[x].parent;
            if( nodes[x].parent < 0 )
                ; // root handled by caller
            else if( x == nodes[nodes[x].parent].right )
                nodes[nodes[x].parent].right = y;
            else
                nodes[nodes[x].parent].left = y;
            nodes[y].right = x;
            nodes[x].parent = y;
        };

        int32_t root = -1;

        for( uint32_t gidx : aOrder )
        {
            int32_t z = static_cast<int32_t>( nodes.size() );
            LOCAL_NODE n;
            n.globalIndex = gidx;
            nodes.push_back( n );

            int32_t y = -1;
            int32_t x = root;
            // We don't keep keys inside LOCAL_NODE.  Since insertion happens in key order, we
            // can descend the right spine directly.
            while( x >= 0 )
            {
                y = x;
                x = nodes[x].right;
            }

            nodes[z].parent = y;
            if( y < 0 )
                root = z;
            else
                nodes[y].right = z;

            int32_t cur = z;
            while( cur != root && nodes[nodes[cur].parent].red )
            {
                int32_t p = nodes[cur].parent;
                int32_t g = nodes[p].parent;

                if( g < 0 )
                    break;

                if( p == nodes[g].left )
                {
                    int32_t u = nodes[g].right;
                    if( u >= 0 && nodes[u].red )
                    {
                        nodes[p].red = false;
                        nodes[u].red = false;
                        nodes[g].red = true;
                        cur = g;
                    }
                    else
                    {
                        if( cur == nodes[p].right )
                        {
                            cur = p;
                            // fix parent links manually after rotation
                            int32_t oldParent = nodes[cur].parent;
                            rotateLeft( cur );
                            if( oldParent >= 0 )
                            {
                                if( nodes[oldParent].right == cur )
                                    nodes[oldParent].right = nodes[cur].parent;
                                else if( nodes[oldParent].left == cur )
                                    nodes[oldParent].left = nodes[cur].parent;
                            }
                            if( root == cur )
                                root = nodes[cur].parent;
                        }
                        p = nodes[cur].parent;
                        g = nodes[p].parent;
                        nodes[p].red = false;
                        if( g >= 0 )
                        {
                            nodes[g].red = true;
                            int32_t gg = nodes[g].parent;
                            rotateRight( g );
                            if( gg >= 0 )
                            {
                                if( nodes[gg].right == g )
                                    nodes[gg].right = nodes[g].parent;
                                else if( nodes[gg].left == g )
                                    nodes[gg].left = nodes[g].parent;
                            }
                            if( root == g )
                                root = nodes[g].parent;
                        }
                        cur = p;
                    }
                }
                else
                {
                    int32_t u = nodes[g].left;
                    if( u >= 0 && nodes[u].red )
                    {
                        nodes[p].red = false;
                        nodes[u].red = false;
                        nodes[g].red = true;
                        cur = g;
                    }
                    else
                    {
                        if( cur == nodes[p].left )
                        {
                            cur = p;
                            int32_t oldParent = nodes[cur].parent;
                            rotateRight( cur );
                            if( oldParent >= 0 )
                            {
                                if( nodes[oldParent].right == cur )
                                    nodes[oldParent].right = nodes[cur].parent;
                                else if( nodes[oldParent].left == cur )
                                    nodes[oldParent].left = nodes[cur].parent;
                            }
                            if( root == cur )
                                root = nodes[cur].parent;
                        }
                        p = nodes[cur].parent;
                        g = nodes[p].parent;
                        nodes[p].red = false;
                        if( g >= 0 )
                        {
                            nodes[g].red = true;
                            int32_t gg = nodes[g].parent;
                            rotateLeft( g );
                            if( gg >= 0 )
                            {
                                if( nodes[gg].right == g )
                                    nodes[gg].right = nodes[g].parent;
                                else if( nodes[gg].left == g )
                                    nodes[gg].left = nodes[g].parent;
                            }
                            if( root == g )
                                root = nodes[g].parent;
                        }
                        cur = p;
                    }
                }
            }

            if( root >= 0 )
                nodes[root].red = false;
        }

        // The tree structure was mutated in place; write it back to aTree using temporary
        // storage.  We store local indices shifted by 0 in left/right fields and a flag in type.
        // The caller maps local indices back to global directory indices.
        aTree.clear();
        aTree.resize( nodes.size() );
        for( size_t ii = 0; ii < nodes.size(); ++ii )
        {
            aTree[ii].type = nodes[ii].red ? 0 : 1;
            aTree[ii].left = nodes[ii].left < 0 ? NOSTREAM : static_cast<uint32_t>( nodes[ii].left );
            aTree[ii].right = nodes[ii].right < 0 ? NOSTREAM : static_cast<uint32_t>( nodes[ii].right );
            aTree[ii].size = nodes[ii].globalIndex; // stash global index
        }
        // root is stored in aTree[0].child by caller? Better: store via special field.
        if( aTree.empty() )
            return;
        // Use child field of the first node to carry root local index (caller reads it).
        aTree[0].child = root < 0 ? NOSTREAM : static_cast<uint32_t>( root );
    }

    // Build valid red-black sibling tree for a storage's children.
    static uint32_t buildSiblingTree( const std::vector<uint32_t>& aIndices,
                                      std::vector<DIR_ENTRY>& aEntries )
    {
        if( aIndices.empty() )
            return NOSTREAM;

        std::vector<uint32_t> order = aIndices;
        std::sort( order.begin(), order.end(), [&]( uint32_t a, uint32_t b )
                   {
                       return cfLess( aEntries[a].name, aEntries[b].name );
                   } );

        // Insert in key order using a local RB tree; for sorted insertion, the keys are in
        // ascending order and we can keep a right spine.
        struct LOCAL
        {
            uint32_t gidx;
            int32_t  left = -1;
            int32_t  right = -1;
            int32_t  parent = -1;
            bool     red = true;
        };

        std::vector<LOCAL> nodes;
        nodes.reserve( order.size() );
        int32_t root = -1;

        auto rotateLeft = [&]( int32_t x )
        {
            int32_t y = nodes[x].right;
            nodes[x].right = nodes[y].left;
            if( nodes[y].left >= 0 )
                nodes[nodes[y].left].parent = x;
            int32_t p = nodes[x].parent;
            nodes[y].parent = p;
            if( p < 0 )
                root = y;
            else if( nodes[p].left == x )
                nodes[p].left = y;
            else
                nodes[p].right = y;
            nodes[y].left = x;
            nodes[x].parent = y;
        };

        auto rotateRight = [&]( int32_t x )
        {
            int32_t y = nodes[x].left;
            nodes[x].left = nodes[y].right;
            if( nodes[y].right >= 0 )
                nodes[nodes[y].right].parent = x;
            int32_t p = nodes[x].parent;
            nodes[y].parent = p;
            if( p < 0 )
                root = y;
            else if( nodes[p].right == x )
                nodes[p].right = y;
            else
                nodes[p].left = y;
            nodes[y].right = x;
            nodes[x].parent = y;
        };

        for( uint32_t gidx : order )
        {
            int32_t z = static_cast<int32_t>( nodes.size() );
            LOCAL   n;
            n.gidx = gidx;
            nodes.push_back( n );

            int32_t y = -1;
            int32_t x = root;
            while( x >= 0 )
            {
                y = x;
                // In-order keys: descend right spine for sorted order.
                x = nodes[x].right;
            }

            nodes[z].parent = y;
            if( y < 0 )
                root = z;
            else
                nodes[y].right = z;

            int32_t cur = z;
            while( cur != root && nodes[nodes[cur].parent].red )
            {
                int32_t p = nodes[cur].parent;
                int32_t g = nodes[p].parent;
                if( g < 0 )
                    break;

                if( p == nodes[g].left )
                {
                    int32_t u = nodes[g].right;
                    if( u >= 0 && nodes[u].red )
                    {
                        nodes[p].red = false;
                        nodes[u].red = false;
                        nodes[g].red = true;
                        cur = g;
                    }
                    else
                    {
                        if( cur == nodes[p].right )
                        {
                            rotateLeft( p );
                            cur = p;
                        }
                        p = nodes[cur].parent;
                        g = nodes[p].parent;
                        nodes[p].red = false;
                        if( g >= 0 )
                        {
                            nodes[g].red = true;
                            rotateRight( g );
                        }
                        cur = p;
                    }
                }
                else
                {
                    int32_t u = nodes[g].left;
                    if( u >= 0 && nodes[u].red )
                    {
                        nodes[p].red = false;
                        nodes[u].red = false;
                        nodes[g].red = true;
                        cur = g;
                    }
                    else
                    {
                        if( cur == nodes[p].left )
                        {
                            rotateRight( p );
                            cur = p;
                        }
                        p = nodes[cur].parent;
                        g = nodes[p].parent;
                        nodes[p].red = false;
                        if( g >= 0 )
                        {
                            nodes[g].red = true;
                            rotateLeft( g );
                        }
                        cur = p;
                    }
                }
            }

            if( root >= 0 )
                nodes[root].red = false;
        }

        for( LOCAL& n : nodes )
        {
            DIR_ENTRY& e = aEntries[n.gidx];
            e.color = n.red ? 0 : 1;
            e.left = n.left < 0 ? NOSTREAM : nodes[n.left].gidx;
            e.right = n.right < 0 ? NOSTREAM : nodes[n.right].gidx;
        }

        return nodes[root].gidx;
    }

    void assignTree( NODE* aNode, const std::map<const NODE*, uint32_t>& aIndexMap,
                     std::vector<DIR_ENTRY>& aEntries, uint32_t aEntryIndex ) const
    {
        std::vector<uint32_t> childIndices;

        for( auto& [key, child] : aNode->children )
            childIndices.push_back( aIndexMap.at( child ) );

        uint32_t treeRoot = buildSiblingTree( childIndices, aEntries );
        aEntries[aEntryIndex].child = treeRoot;

        for( auto& [key, child] : aNode->children )
        {
            if( child->isStorage )
                assignTree( child, aIndexMap, aEntries, aIndexMap.at( child ) );
        }
    }

    bool writeImpl( const std::string& aPath )
    {
        // 1. Assign directory entries.
        std::vector<DIR_ENTRY>         entries;
        std::map<const NODE*, uint32_t> indexMap;

        DIR_ENTRY rootEntry;
        rootEntry.name = u"Root Entry";
        rootEntry.type = 5;
        rootEntry.color = 1;
        entries.push_back( rootEntry );
        indexMap[&m_root] = 0;

        collectNodes( &m_root, entries, indexMap );
        assignTree( &m_root, indexMap, entries, 0 );

        // Collect streams.
        std::vector<STREAM_DATA> streams;

        for( size_t ii = 1; ii < entries.size(); ++ii )
        {
            if( entries[ii].type != 2 )
                continue;

            STREAM_DATA sd;
            sd.dirIndex = static_cast<uint32_t>( ii );
            // Locate data by entry path is awkward; instead walk nodes and map by index.
            streams.push_back( sd );
        }

        // Fill stream data by walking nodes in the same order as collectNodes().
        std::map<uint32_t, size_t> streamByDir;

        for( size_t ii = 0; ii < streams.size(); ++ii )
            streamByDir[streams[ii].dirIndex] = ii;

        std::function<void( NODE* )> visit = [&]( NODE* aNode )
        {
            for( auto& [key, child] : aNode->children )
            {
                if( !child->isStorage )
                {
                    uint32_t idx = indexMap.at( child );
                    STREAM_DATA& sd = streams[streamByDir.at( idx )];
                    sd.data = child->data;
                    sd.size = child->data.size();
                }
            }

            for( auto& [key, child] : aNode->children )
            {
                if( child->isStorage )
                    visit( child );
            }
        };
        visit( &m_root );

        // 2. Allocate sectors and build FAT / miniFAT.
        std::vector<std::vector<uint8_t>> sectors;
        std::vector<uint32_t>             fat;
        std::vector<uint8_t>              miniStream;
        std::vector<uint32_t>             miniFAT;

        auto allocSector = [&]() -> uint32_t
        {
            uint32_t idx = static_cast<uint32_t>( sectors.size() );
            sectors.emplace_back( SECTOR_SIZE, 0 );
            fat.push_back( FREE_SECT );
            return idx;
        };

        auto writeSectorBytes = [&]( uint32_t aFirstSector, uint32_t aOffset, const uint8_t* aData,
                                     size_t aLen )
        {
            while( aLen > 0 )
            {
                uint32_t off = aOffset % SECTOR_SIZE;
                std::vector<uint8_t>& sec = sectors[aFirstSector + aOffset / SECTOR_SIZE];
                size_t chunk = std::min( aLen, static_cast<size_t>( SECTOR_SIZE - off ) );
                memcpy( sec.data() + off, aData, chunk );
                aData += chunk;
                aLen -= chunk;
                aOffset += static_cast<uint32_t>( chunk );
            }
        };

        // Regular streams.
        for( STREAM_DATA& sd : streams )
        {
            if( sd.size == 0 )
            {
                entries[sd.dirIndex].startSector = END_OF_CHAIN;
                entries[sd.dirIndex].size = 0;
                continue;
            }

            if( sd.size >= MINI_STREAM_CUTOFF )
            {
                uint32_t count = static_cast<uint32_t>( ( sd.size + SECTOR_SIZE - 1 ) / SECTOR_SIZE );
                uint32_t first = static_cast<uint32_t>( sectors.size() );
                for( uint32_t ii = 0; ii < count; ++ii )
                    allocSector();
                for( uint32_t ii = 0; ii < count; ++ii )
                    fat[first + ii] = ( ii + 1 < count ) ? first + ii + 1 : END_OF_CHAIN;
                writeSectorBytes( first, 0, sd.data.data(), sd.data.size() );
                entries[sd.dirIndex].startSector = first;
                entries[sd.dirIndex].size = sd.size;
            }
            else
            {
                uint32_t miniCount = static_cast<uint32_t>(
                        ( sd.size + MINI_SECTOR_SIZE - 1 ) / MINI_SECTOR_SIZE );
                uint32_t first = static_cast<uint32_t>( miniFAT.size() );
                size_t   oldSize = miniStream.size();
                miniStream.resize( oldSize + miniCount * MINI_SECTOR_SIZE, 0 );
                memcpy( miniStream.data() + oldSize, sd.data.data(), sd.data.size() );
                for( uint32_t ii = 0; ii < miniCount; ++ii )
                    miniFAT.push_back( ii + 1 < miniCount ? first + ii + 1 : END_OF_CHAIN );
                entries[sd.dirIndex].startSector = first;
                entries[sd.dirIndex].size = sd.size;
            }
        }

        // Allocate mini stream container in regular sectors.
        uint32_t miniStreamFirst = END_OF_CHAIN;
        uint32_t miniStreamSectors = 0;

        if( !miniStream.empty() )
        {
            miniStreamSectors = static_cast<uint32_t>(
                    ( miniStream.size() + SECTOR_SIZE - 1 ) / SECTOR_SIZE );
            miniStreamFirst = static_cast<uint32_t>( sectors.size() );
            for( uint32_t ii = 0; ii < miniStreamSectors; ++ii )
                allocSector();
            for( uint32_t ii = 0; ii < miniStreamSectors; ++ii )
                fat[miniStreamFirst + ii] =
                        ( ii + 1 < miniStreamSectors ) ? miniStreamFirst + ii + 1 : END_OF_CHAIN;
            writeSectorBytes( miniStreamFirst, 0, miniStream.data(), miniStream.size() );
        }

        // Directory sectors.
        size_t dirBytes = entries.size() * 128;
        uint32_t dirSectorCount =
                static_cast<uint32_t>( ( dirBytes + SECTOR_SIZE - 1 ) / SECTOR_SIZE );
        uint32_t dirFirst = static_cast<uint32_t>( sectors.size() );
        for( uint32_t ii = 0; ii < dirSectorCount; ++ii )
            allocSector();
        for( uint32_t ii = 0; ii < dirSectorCount; ++ii )
            fat[dirFirst + ii] =
                    ( ii + 1 < dirSectorCount ) ? dirFirst + ii + 1 : END_OF_CHAIN;

        // Mini FAT sectors.
        uint32_t miniFatFirst = END_OF_CHAIN;
        uint32_t miniFatSectorCount = 0;

        if( !miniFAT.empty() )
        {
            size_t mfBytes = miniFAT.size() * 4;
            miniFatSectorCount =
                    static_cast<uint32_t>( ( mfBytes + SECTOR_SIZE - 1 ) / SECTOR_SIZE );
            miniFatFirst = static_cast<uint32_t>( sectors.size() );
            for( uint32_t ii = 0; ii < miniFatSectorCount; ++ii )
                allocSector();
            for( uint32_t ii = 0; ii < miniFatSectorCount; ++ii )
                fat[miniFatFirst + ii] =
                        ( ii + 1 < miniFatSectorCount ) ? miniFatFirst + ii + 1 : END_OF_CHAIN;
        }

        // Compute FAT and DIFAT sector counts.
        uint32_t baseSectors = static_cast<uint32_t>( sectors.size() );
        uint32_t fatCount = 0;
        uint32_t difCount = 0;

        for( int iter = 0; iter < 16; ++iter )
        {
            uint32_t total = baseSectors + fatCount + difCount;
            uint32_t newFat = ( total * 4 + SECTOR_SIZE - 1 ) / SECTOR_SIZE;
            uint32_t newDif = newFat <= 109 ? 0 : ( newFat - 109 + 126 ) / 127;

            if( newFat == fatCount && newDif == difCount )
                break;

            fatCount = newFat;
            difCount = newDif;
        }

        uint32_t difFirst = END_OF_CHAIN;
        std::vector<uint32_t> difSectorIds;

        if( difCount > 0 )
        {
            difFirst = static_cast<uint32_t>( sectors.size() );
            for( uint32_t ii = 0; ii < difCount; ++ii )
            {
                difSectorIds.push_back( static_cast<uint32_t>( sectors.size() ) );
                allocSector();
                fat.back() = DIF_SECT;
            }
        }

        uint32_t fatFirst = static_cast<uint32_t>( sectors.size() );
        std::vector<uint32_t> fatSectorIds;

        for( uint32_t ii = 0; ii < fatCount; ++ii )
        {
            fatSectorIds.push_back( static_cast<uint32_t>( sectors.size() ) );
            allocSector();
            fat.back() = FAT_SECT;
        }

        // Pad FAT to cover all sectors.
        size_t fatEntriesNeeded = static_cast<size_t>( fatCount ) * SECTOR_SIZE / 4;

        if( fat.size() < fatEntriesNeeded )
            fat.resize( fatEntriesNeeded, FREE_SECT );

        // 3. Serialize directory entries.
        std::vector<uint8_t> dirBuffer( dirSectorCount * SECTOR_SIZE, 0 );

        auto writeDirEntry = [&]( size_t aIndex, const DIR_ENTRY& aEntry )
        {
            uint8_t* p = dirBuffer.data() + aIndex * 128;
            memset( p, 0, 128 );

            size_t maxChars = aEntry.name.size() < 31 ? aEntry.name.size() : 31;
            for( size_t ii = 0; ii < maxChars; ++ii )
            {
                p[ii * 2] = static_cast<uint8_t>( aEntry.name[ii] & 0xFF );
                p[ii * 2 + 1] = static_cast<uint8_t>( ( aEntry.name[ii] >> 8 ) & 0xFF );
            }
            uint16_t nameLen = static_cast<uint16_t>( ( maxChars + 1 ) * 2 );
            p[64] = static_cast<uint8_t>( nameLen & 0xFF );
            p[65] = static_cast<uint8_t>( nameLen >> 8 );
            p[66] = aEntry.type;
            p[67] = aEntry.color;

            auto put32 = [&]( size_t off, uint32_t v )
            {
                p[off] = v & 0xFF;
                p[off + 1] = ( v >> 8 ) & 0xFF;
                p[off + 2] = ( v >> 16 ) & 0xFF;
                p[off + 3] = ( v >> 24 ) & 0xFF;
            };

            put32( 68, aEntry.left );
            put32( 72, aEntry.right );
            put32( 76, aEntry.child );
            put32( 116, aEntry.startSector );
            // 64-bit size in v3: low 32 bits at 120; high 32 must be zero.
            put32( 120, static_cast<uint32_t>( aEntry.size & 0xFFFFFFFFULL ) );
            put32( 124, 0 );
        };

        // Root entry needs mini stream pointers.
        entries[0].startSector = miniStreamFirst;
        entries[0].size = miniStream.size();

        for( size_t ii = 0; ii < entries.size(); ++ii )
            writeDirEntry( ii, entries[ii] );

        writeSectorBytes( dirFirst, 0, dirBuffer.data(), dirBuffer.size() );

        // Serialize miniFAT.
        if( !miniFAT.empty() )
        {
            std::vector<uint8_t> mfBuffer( miniFatSectorCount * SECTOR_SIZE, 0xFF );
            for( size_t ii = 0; ii < miniFAT.size(); ++ii )
            {
                uint32_t v = miniFAT[ii];
                mfBuffer[ii * 4] = v & 0xFF;
                mfBuffer[ii * 4 + 1] = ( v >> 8 ) & 0xFF;
                mfBuffer[ii * 4 + 2] = ( v >> 16 ) & 0xFF;
                mfBuffer[ii * 4 + 3] = ( v >> 24 ) & 0xFF;
            }
            writeSectorBytes( miniFatFirst, 0, mfBuffer.data(), mfBuffer.size() );
        }

        // Serialize FAT sectors.
        {
            std::vector<uint8_t> fatBuffer( fatCount * SECTOR_SIZE, 0xFF );
            for( size_t ii = 0; ii < fat.size() && ii < fatEntriesNeeded; ++ii )
            {
                uint32_t v = fat[ii];
                fatBuffer[ii * 4] = v & 0xFF;
                fatBuffer[ii * 4 + 1] = ( v >> 8 ) & 0xFF;
                fatBuffer[ii * 4 + 2] = ( v >> 16 ) & 0xFF;
                fatBuffer[ii * 4 + 3] = ( v >> 24 ) & 0xFF;
            }
            writeSectorBytes( fatFirst, 0, fatBuffer.data(), fatBuffer.size() );
        }

        // Serialize DIFAT sectors.
        if( difCount > 0 )
        {
            std::vector<uint32_t> remainingFatIds( fatSectorIds.begin() + 109,
                                                   fatSectorIds.end() );
            size_t nextFat = 0;

            for( uint32_t ii = 0; ii < difCount; ++ii )
            {
                std::vector<uint8_t> buf( SECTOR_SIZE, 0xFF );
                for( int jj = 0; jj < 127; ++jj )
                {
                    uint32_t v = ( nextFat < remainingFatIds.size() )
                                         ? remainingFatIds[nextFat++]
                                         : FREE_SECT;
                    buf[jj * 4] = v & 0xFF;
                    buf[jj * 4 + 1] = ( v >> 8 ) & 0xFF;
                    buf[jj * 4 + 2] = ( v >> 16 ) & 0xFF;
                    buf[jj * 4 + 3] = ( v >> 24 ) & 0xFF;
                }
                uint32_t nextDif = ( ii + 1 < difCount ) ? difSectorIds[ii + 1] : END_OF_CHAIN;
                buf[127 * 4] = nextDif & 0xFF;
                buf[127 * 4 + 1] = ( nextDif >> 8 ) & 0xFF;
                buf[127 * 4 + 2] = ( nextDif >> 16 ) & 0xFF;
                buf[127 * 4 + 3] = ( nextDif >> 24 ) & 0xFF;
                writeSectorBytes( difSectorIds[ii], 0, buf.data(), buf.size() );
            }
        }

        // 4. Serialize header and sectors to file.
        std::vector<uint8_t> file;
        file.reserve( SECTOR_SIZE + sectors.size() * SECTOR_SIZE );
        file.resize( SECTOR_SIZE, 0 );

        static const uint8_t signature[8] = { 0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1 };
        memcpy( file.data(), signature, 8 );

        auto put16 = [&]( size_t off, uint16_t v )
        {
            file[off] = v & 0xFF;
            file[off + 1] = ( v >> 8 ) & 0xFF;
        };
        auto put32 = [&]( size_t off, uint32_t v )
        {
            file[off] = v & 0xFF;
            file[off + 1] = ( v >> 8 ) & 0xFF;
            file[off + 2] = ( v >> 16 ) & 0xFF;
            file[off + 3] = ( v >> 24 ) & 0xFF;
        };
        put16( 24, 0x003E );  // minor version
        put16( 26, 0x0003 );  // major version 3
        put16( 28, 0xFFFE );  // little endian
        put16( 30, 9 );       // sector shift 512
        put16( 32, 6 );       // mini sector shift 64
        put32( 40, 0 );       // number of directory sectors (v3)
        put32( 44, fatCount );
        put32( 48, dirFirst );
        put32( 52, 0 );       // transaction signature
        put32( 56, MINI_STREAM_CUTOFF );
        put32( 60, miniFatFirst );
        put32( 64, miniFatSectorCount );
        put32( 68, difFirst );
        put32( 72, difCount );

        for( int ii = 0; ii < 109; ++ii )
        {
            uint32_t v = ( static_cast<size_t>( ii ) < fatSectorIds.size() )
                                 ? fatSectorIds[ii]
                                 : FREE_SECT;
            put32( 76 + ii * 4, v );
        }

        for( const auto& sec : sectors )
            file.insert( file.end(), sec.begin(), sec.end() );

        FILE* fp = fopen( aPath.c_str(), "wb" );
        if( !fp )
        {
            m_error = "Cannot open output file";
            return false;
        }

        size_t written = fwrite( file.data(), 1, file.size(), fp );
        fclose( fp );

        if( written != file.size() )
        {
            m_error = "Failed writing output file";
            return false;
        }

        return true;
    }

private:
    NODE        m_root;
    std::string m_error;
};

#endif // ALTIUM_COMPOUND_FILE_WRITER_H
