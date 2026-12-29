#!/usr/bin/env python3
"""Our three changes to libtorrent, applied by tools/get-deps.sh. Running it twice changes nothing.

1. libtorrent gives a file its final size when it first opens it. exFAT and FAT32 have no sparse files, so the
drive would fill the whole file with zeros before the first piece is written. The size is now set by
tor_set_file_size (src/torrent.cpp), which leaves such files to grow as they are written.

2. A torrent may carry symbolic links, and they come from strangers. They are never created.

3. In order, libtorrent looks for the pieces with top priority until the first piece without it, in a list that also goes
by how many people have a piece, and then leaves out all of them. A piece most people have was asked of nobody. Only the
ones it did look at are left out now.
"""
from pathlib import Path

SRC = Path(__file__).resolve().parent.parent / "third_party/libtorrent-rasterbar-2.1.3/src"
CHANGES = [
    ("file.cpp",
     "		if (ftruncate(m_fd, static_cast<off_t>(size)) < 0)\n		{\n			int const err = errno;",
     "		if (::tor_set_file_size(std::string(name).c_str(), m_fd, size) < 0)\n		{\n			int const err = errno;"),
    ("file.cpp",
     "#include \"libtorrent/aux_/open_mode.hpp\"\n",
     "#include \"libtorrent/aux_/open_mode.hpp\"\nextern \"C\" int tor_set_file_size(char const* path, int fd, long long size);\n"),
    ("storage_utils.cpp",
     "storage_error& ec)\n	{\n#if TORRENT_HAS_SYMLINK\n		create_directories(parent_path(link), ec.ec);",
     "storage_error& ec)\n	{\n		return; // PS5 Download Manager: never\n#if TORRENT_HAS_SYMLINK\n		create_directories(parent_path(link), ec.ec);"),
    ("piece_picker.cpp",
     "			for (auto i = m_pieces.begin();\n				i != m_pieces.end() && piece_priority(*i) == top_priority; ++i)\n			{\n",
     "			prio_index_t looked_at{0};\n			for (auto i = m_pieces.begin();\n				i != m_pieces.end() && piece_priority(*i) == top_priority; ++i)\n			{\n				++looked_at;\n"),
    ("piece_picker.cpp",
     "				for (piece_index_t i = m_cursor; i < m_reverse_cursor; ++i)\n				{\n					if (!is_piece_free(i, pieces)) continue;\n					// we've already added high priority pieces\n					if (piece_priority(i) == top_priority) continue;",
     "				for (piece_index_t i = m_cursor; i < m_reverse_cursor; ++i)\n				{\n					if (!is_piece_free(i, pieces)) continue;\n					// we've already added high priority pieces\n					if (piece_priority(i) == top_priority && m_piece_map[i].index < looked_at) continue;"),
]
for name, old, new in CHANGES:
    s = (SRC / name).read_text(encoding="utf-8")
    if new in s:
        continue
    assert s.count(old) == 1, (name, old[:60])
    (SRC / name).write_text(s.replace(old, new), encoding="utf-8", newline="\n")
print("libtorrent patched")
