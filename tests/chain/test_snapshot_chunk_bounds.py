#!/usr/bin/env python3
"""Snapshot serving: the chunk a client can make the server read is bounded.

Compiles detail::snapshot_chunk_length() from plugins/snapshot/plugin.cpp on its own and
checks its boundaries, then asserts the serving loop uses it before it seeks or allocates.

Run: python3 tests/chain/test_snapshot_chunk_bounds.py [--baseline]
  --baseline  run against origin/master (expected to fail before the fix).
"""
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'p2p'))
from test_corruption_recovery import method  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
PATH = 'plugins/snapshot/plugin.cpp'
source = (subprocess.check_output(['git', 'show', 'origin/master:' + PATH], cwd=ROOT, text=True)
          if '--baseline' in sys.argv else (ROOT / PATH).read_text())

SIG = 'inline uint32_t snapshot_chunk_length('
if SIG not in source:
    sys.exit('FAIL: snapshot_chunk_length() is missing from ' + PATH)
helper = method(source, SIG)

serve = method(source, 'void snapshot_plugin::plugin_impl::handle_connection(')
call = serve.find('detail::snapshot_chunk_length(req.offset, req.chunk_size, file_size)')
if call < 0 or call > serve.find('chunk_in.seekg(req.offset') or call > serve.find('reply_data.data.resize('):
    sys.exit('FAIL: handle_connection() does not bound the chunk before it seeks and allocates')

fixture = r'''
#include <algorithm>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#define FC_ASSERT(cond, ...) do { if (!(cond)) throw std::runtime_error("assert"); } while (0)
HELPER
static int bad = 0;
static void expect(uint64_t off, uint32_t size, uint64_t file, int64_t want) {
    int64_t got;
    try { got = snapshot_chunk_length(off, size, file); } catch (const std::exception&) { got = -1; }
    if (got != want) { std::cerr << "FAIL off=" << off << " size=" << size << " file=" << file
                                 << " got=" << got << " want=" << want << "\n"; ++bad; }
}
int main() {
    const uint64_t MB = 1048576, F = 10 * MB + 123;
    expect(0, MB, F, MB);                    // the size clients ask for
    expect(0, MB + 1, F, MB);                // one byte over the cap
    expect(0, 0xFFFFFFFFu, F, MB);           // the ~4 GB request
    expect(F - 123, MB, F, 123);             // last partial chunk
    expect(F - 1, MB, F, 1);                 // last byte
    expect(F, MB, F, 0);                     // exactly at the end: empty, is_last
    expect(F + 1, MB, F, -1);                // one past the end is refused, no wrap
    expect(UINT64_MAX, MB, F, -1);           // far past the end
    expect(0, MB, 0, 0);                     // empty file
    expect(0, 0, F, 0);                      // a zero-size ask stays zero
    if (bad) return 1;
    std::cout << "PASS: snapshot chunk bounded by the 1 MB cap and the end of the file\n";
}
'''.replace('HELPER', helper)

with tempfile.TemporaryDirectory(prefix='viz-snapshot-chunk-') as tmp:
    p = Path(tmp)
    (p / 'test.cpp').write_text(fixture)
    subprocess.run(['c++', '-std=c++17', '-O0', '-Wall', '-Wextra', str(p / 'test.cpp'), '-o', str(p / 'test')], check=True)
    sys.exit(subprocess.run([str(p / 'test')]).returncode)
