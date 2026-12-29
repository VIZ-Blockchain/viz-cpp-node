#include <algorithm>
#include <cstring>
#include <fstream>
#include <thread>
#include <graphene/chain/dlt_block_log.hpp>
#include <boost/iostreams/device/mapped_file.hpp>
#include <boost/filesystem.hpp>
#include <boost/thread/shared_mutex.hpp>
#include <boost/thread/locks.hpp>

namespace graphene { namespace chain {
    namespace detail {
        using read_write_mutex = boost::shared_mutex;
        using read_lock = boost::shared_lock<read_write_mutex>;
        using write_lock = boost::unique_lock<read_write_mutex>;
        static constexpr boost::iostreams::stream_offset dlt_min_valid_file_size = sizeof(uint64_t);

        // Index header size: 8 bytes for start_block_num
        static constexpr std::size_t INDEX_HEADER_SIZE = sizeof(uint64_t);

        class dlt_block_log_impl {
        public:
            optional<signed_block> head;
            block_id_type head_id;
            uint32_t _start_block_num = 0; // cached from index header

            std::string block_path;
            std::string index_path;
            boost::iostreams::mapped_file block_mapped_file;
            boost::iostreams::mapped_file index_mapped_file;
            read_write_mutex mutex;

            // Logical file sizes tracked independently of mapped_file.size().
            // After thousands of resize() cycles (close→truncate→remap),
            // mapped_file.size() can return stale values, causing
            // get_block_pos() to reject valid block numbers.  By tracking
            // logical sizes ourselves we avoid this bug.
            std::size_t _logical_block_size = 0;
            std::size_t _logical_index_size = 0;
            uint64_t _resize_count = 0; // for diagnostics
            // Bumped on every open()/close(): a chunked rewrite checks it between slices
            // to notice that the log was reset/reopened under it.
            uint64_t _epoch = 0;

            bool has_block_records() const {
                auto size = block_mapped_file.size();
                return (size > dlt_min_valid_file_size);
            }

            bool has_index_records() const {
                // Index must have at least the header + one entry
                auto size = index_mapped_file.size();
                return (size > INDEX_HEADER_SIZE);
            }

            std::size_t get_mapped_size(const boost::iostreams::mapped_file& mapped_file) const {
                auto size = mapped_file.size();
                if (size < dlt_min_valid_file_size) {
                    return 0;
                }
                return size;
            }

            // Use logical sizes (tracked by us) instead of mapped_file.size()
            // to avoid stale mapping metadata after many resize() cycles.
            std::size_t logical_block_size() const {
                return _logical_block_size >= dlt_min_valid_file_size ? _logical_block_size : 0;
            }
            std::size_t logical_index_size() const {
                return _logical_index_size >= dlt_min_valid_file_size ? _logical_index_size : 0;
            }

            // Sync logical sizes from actual mapped file sizes (call after open/reopen)
            void sync_logical_sizes() {
                _logical_block_size = block_mapped_file.is_open() ? block_mapped_file.size() : 0;
                _logical_index_size = index_mapped_file.is_open() ? index_mapped_file.size() : 0;
            }

            // Detect and fix stale mapping: if mapped_file.size() disagrees
            // with our tracked logical size, close and reopen the file.
            void heal_if_stale() {
                if (block_mapped_file.is_open()) {
                    auto actual = block_mapped_file.size();
                    if (actual != _logical_block_size) {
                        wlog("DLT block log: STALE block mapping detected "
                             "(mapped_size=${actual}, logical_size=${logical}). Reopening.",
                             ("actual", actual)("logical", _logical_block_size));
                        block_mapped_file.close();
                        open_block_mapped_file();
                        // After reopen, the mapping should reflect the actual file size
                        _logical_block_size = block_mapped_file.size();
                    }
                }
                if (index_mapped_file.is_open()) {
                    auto actual = index_mapped_file.size();
                    if (actual != _logical_index_size) {
                        wlog("DLT block log: STALE index mapping detected "
                             "(mapped_size=${actual}, logical_size=${logical}). Reopening.",
                             ("actual", actual)("logical", _logical_index_size));
                        index_mapped_file.close();
                        open_index_mapped_file();
                        _logical_index_size = index_mapped_file.size();
                    }
                }
            }

            uint64_t get_uint64(const boost::iostreams::mapped_file& mapped_file, std::size_t pos) const {
                uint64_t value;
                FC_ASSERT(get_mapped_size(mapped_file) >= pos + sizeof(value));
                auto* ptr = mapped_file.data() + pos;
                std::memcpy(&value, ptr, sizeof(value));
                return value;
            }

            uint64_t get_last_uint64(const boost::iostreams::mapped_file& mapped_file) const {
                uint64_t value;
                auto size = get_mapped_size(mapped_file);
                FC_ASSERT(size >= sizeof(value));
                auto* ptr = mapped_file.data() + size - sizeof(value);
                std::memcpy(&value, ptr, sizeof(value));
                return value;
            }

            uint64_t get_block_pos(uint32_t block_num) const {
                if (!head.valid() || _start_block_num == 0) {
                    return dlt_block_log::npos;
                }
                uint32_t head_num = protocol::block_header::num_from_id(head_id);
                if (block_num < _start_block_num || block_num > head_num) {
                    return dlt_block_log::npos;
                }
                // Index entry is at: header(8) + 8 * (block_num - start_block_num)
                std::size_t idx_offset = INDEX_HEADER_SIZE + sizeof(uint64_t) * (block_num - _start_block_num);
                // Use our tracked logical size instead of mapped_file.size()
                // to avoid stale mapping metadata after many resizes.
                auto idx_size = logical_index_size();
                if (idx_offset + sizeof(uint64_t) > idx_size) {
                    return dlt_block_log::npos;
                }
                return get_uint64(index_mapped_file, idx_offset);
            }

            uint64_t read_block(uint64_t pos, signed_block& block) const {
                const auto file_size = logical_block_size();
                FC_ASSERT(file_size > pos,
                    "DLT block log: read_block pos=${pos} >= logical_size=${size}",
                    ("pos", pos)("size", file_size));

                const auto* ptr = block_mapped_file.data() + pos;
                const auto available_size = file_size - pos;
                const auto max_block_size = std::min<std::size_t>(available_size, CHAIN_BLOCK_SIZE);

                fc::datastream<const char*> ds(ptr, max_block_size);
                fc::raw::unpack(ds, block);

                const auto end_pos = pos + ds.tellp();
                FC_ASSERT(get_uint64(block_mapped_file, end_pos) == pos);

                return end_pos + sizeof(uint64_t);
            }

            signed_block read_head() const {
                auto pos = get_last_uint64(block_mapped_file);
                signed_block block;
                read_block(pos, block);
                return block;
            }

            void create_nonexist_file(const std::string& path) const {
                if (!boost::filesystem::is_regular_file(path) || boost::filesystem::file_size(path) == 0) {
                    std::ofstream stream(path, std::ios::out|std::ios::binary);
                    stream << '\0';
                    stream.close();
                }
            }

            void open_block_mapped_file() {
                create_nonexist_file(block_path);
                block_mapped_file.open(block_path, boost::iostreams::mapped_file::readwrite);
            }

            void open_index_mapped_file() {
                create_nonexist_file(index_path);
                index_mapped_file.open(index_path, boost::iostreams::mapped_file::readwrite);
            }

            void construct_index() {
                ilog("DLT block log: reconstructing index...");
                index_mapped_file.close();
                boost::filesystem::remove_all(index_path);
                open_index_mapped_file();

                // Walk the data file to find the first block number
                uint64_t pos = 0;
                uint64_t end_pos = get_last_uint64(block_mapped_file);
                signed_block first_block;
                read_block(pos, first_block);
                uint32_t first_num = first_block.block_num();

                // Calculate number of entries needed
                uint32_t head_num = head->block_num();
                uint32_t count = head_num - first_num + 1;

                // Allocate header + entries
                index_mapped_file.resize(INDEX_HEADER_SIZE + count * sizeof(uint64_t));

                // Write header: start_block_num
                { uint64_t tmp = first_num; std::memcpy(index_mapped_file.data(), &tmp, sizeof(tmp)); }
                _start_block_num = first_num;

                // Write entries
                pos = 0;
                auto* idx_ptr = index_mapped_file.data() + INDEX_HEADER_SIZE;
                signed_block tmp_block;

                while (pos <= end_pos) {
                    std::memcpy(idx_ptr, &pos, sizeof(pos));
                    pos = read_block(pos, tmp_block);
                    idx_ptr += sizeof(uint64_t);
                }
                sync_logical_sizes();
            }

            void open(const fc::path& file) { try {
                ++_epoch;
                block_mapped_file.close();
                index_mapped_file.close();
                head.reset();
                head_id = block_id_type();
                _start_block_num = 0;

                block_path = file.string();
                index_path = boost::filesystem::path(file.string() + ".index").string();

                // Recover from a crash during truncate_before():
                // If .bak files exist but originals are missing/empty, restore from backup.
                std::string bak_block = block_path + ".bak";
                std::string bak_index = index_path + ".bak";
                if (boost::filesystem::exists(bak_block)) {
                    if (!boost::filesystem::is_regular_file(block_path) || boost::filesystem::file_size(block_path) <= 1) {
                        ilog("DLT block log: restoring data from .bak after interrupted truncation");
                        boost::filesystem::remove_all(block_path);
                        boost::filesystem::rename(bak_block, block_path);
                    } else {
                        boost::filesystem::remove_all(bak_block);
                    }
                }
                if (boost::filesystem::exists(bak_index)) {
                    if (!boost::filesystem::is_regular_file(index_path) || boost::filesystem::file_size(index_path) <= 1) {
                        ilog("DLT block log: restoring index from .bak after interrupted truncation");
                        boost::filesystem::remove_all(index_path);
                        boost::filesystem::rename(bak_index, index_path);
                    } else {
                        boost::filesystem::remove_all(bak_index);
                    }
                }
                // Also clean up stale .tmp files from interrupted truncation
                std::string tmp_block = block_path + ".tmp";
                std::string tmp_index = index_path + ".tmp";
                if (boost::filesystem::exists(tmp_block)) {
                    boost::filesystem::remove_all(tmp_block);
                }
                if (boost::filesystem::exists(tmp_index)) {
                    boost::filesystem::remove_all(tmp_index);
                }

                open_block_mapped_file();
                open_index_mapped_file();
                sync_logical_sizes();  // Must sync before read_head()/construct_index()

                if (has_block_records()) {
                    ilog("DLT block log: data file is nonempty");
                    head = read_head();
                    head_id = head->id();

                    if (has_index_records()) {
                        ilog("DLT block log: index file is nonempty");
                        // Read start_block_num from header
                        _start_block_num = static_cast<uint32_t>(get_uint64(index_mapped_file, 0));

                        // Validate: last index entry should match last block_log position
                        auto block_pos = get_last_uint64(block_mapped_file);
                        auto index_pos = get_last_uint64(index_mapped_file);

                        if (block_pos != index_pos) {
                            ilog("DLT block log: index mismatch, reconstructing");
                            construct_index();
                        }
                    } else {
                        ilog("DLT block log: index is empty, constructing");
                        construct_index();
                    }

                    ilog("DLT block log: opened with blocks ${s}-${h}",
                         ("s", _start_block_num)("h", head->block_num()));
                    sync_logical_sizes();  // Re-sync after potential construct_index() resize
                } else if (has_index_records()) {
                    // Data empty but index exists -- wipe index
                    ilog("DLT block log: data empty but index exists, wiping");
                    index_mapped_file.close();
                    block_mapped_file.close();
                    boost::filesystem::remove_all(block_path);
                    boost::filesystem::remove_all(index_path);
                    open_block_mapped_file();
                    open_index_mapped_file();
                }
                sync_logical_sizes();
            } FC_LOG_AND_RETHROW() }

            uint64_t append(const signed_block& b, const std::vector<char>& data) { try {
                const auto idx_size = logical_index_size();
                const uint32_t block_num = b.block_num();

                if (_start_block_num == 0) {
                    // First block ever written -- initialize the index header
                    _start_block_num = block_num;

                    auto new_idx_size = INDEX_HEADER_SIZE + sizeof(uint64_t);
                    index_mapped_file.resize(new_idx_size);
                    _logical_index_size = new_idx_size;
                    { uint64_t tmp = _start_block_num; std::memcpy(index_mapped_file.data(), &tmp, sizeof(tmp)); }

                    uint64_t block_pos = logical_block_size();

                    auto new_block_size = block_pos + data.size() + sizeof(block_pos);
                    block_mapped_file.resize(new_block_size);
                    _logical_block_size = new_block_size;
                    auto* ptr = block_mapped_file.data() + block_pos;
                    std::memcpy(ptr, data.data(), data.size());
                    ptr += data.size();
                    std::memcpy(ptr, &block_pos, sizeof(block_pos));

                    // Write index entry
                    auto* idx_ptr = index_mapped_file.data() + INDEX_HEADER_SIZE;
                    std::memcpy(idx_ptr, &block_pos, sizeof(block_pos));

                    head = b;
                    head_id = b.id();
                    ++_resize_count;
                    return block_pos;
                }

                // Subsequent blocks -- validate position
                const std::size_t expected_idx_size = INDEX_HEADER_SIZE + sizeof(uint64_t) * (block_num - _start_block_num);
                FC_ASSERT(
                    idx_size == expected_idx_size,
                    "DLT block log: append to index at wrong position.",
                    ("position", idx_size)
                    ("expected", expected_idx_size)
                    ("block_num", block_num)
                    ("start_block_num", _start_block_num));

                uint64_t block_pos = logical_block_size();

                // Write block data + trailing position
                auto new_block_size = block_pos + data.size() + sizeof(block_pos);
                block_mapped_file.resize(new_block_size);
                _logical_block_size = new_block_size;
                auto* ptr = block_mapped_file.data() + block_pos;
                std::memcpy(ptr, data.data(), data.size());
                ptr += data.size();
                std::memcpy(ptr, &block_pos, sizeof(block_pos));

                // Write index entry
                auto new_idx_size = idx_size + sizeof(uint64_t);
                index_mapped_file.resize(new_idx_size);
                _logical_index_size = new_idx_size;
                ptr = index_mapped_file.data() + idx_size;
                std::memcpy(ptr, &block_pos, sizeof(block_pos));

                head = b;
                head_id = b.id();
                ++_resize_count;
                return block_pos;
            } FC_LOG_AND_RETHROW() }

            void close() {
                ++_epoch;
                block_mapped_file.close();
                index_mapped_file.close();
                head.reset();
                head_id = block_id_type();
                _start_block_num = 0;
                _logical_block_size = 0;
                _logical_index_size = 0;
            }
        };
    }

    dlt_block_log::dlt_block_log()
            : my(std::make_unique<detail::dlt_block_log_impl>()) {
    }

    dlt_block_log::~dlt_block_log() {
        flush();
    }

    void dlt_block_log::open(const fc::path& file) {
        detail::write_lock lock(my->mutex);
        my->open(file);
    }

    void dlt_block_log::close() {
        detail::write_lock lock(my->mutex);
        my->close();
    }

    bool dlt_block_log::is_open() const {
        detail::read_lock lock(my->mutex);
        return my->block_mapped_file.is_open();
    }

    uint64_t dlt_block_log::append(const signed_block& block) { try {
        auto data = fc::raw::pack(block);
        detail::write_lock lock(my->mutex);
        return my->append(block, data);
    } FC_LOG_AND_RETHROW() }

    void dlt_block_log::flush() {
        // Not needed -- data is in page cache (memory-mapped)
    }

    optional<signed_block> dlt_block_log::read_block_by_num(uint32_t block_num) const { try {
        detail::read_lock lock(my->mutex);
        optional<signed_block> result;
        uint64_t pos = my->get_block_pos(block_num);
        if (pos != npos) {
            signed_block block;
            my->read_block(pos, block);
            FC_ASSERT(
                block.block_num() == block_num,
                "DLT block log: wrong block read (${returned} != ${expected}).",
                ("returned", block.block_num())
                ("expected", block_num));
            result = std::move(block);
        }
        return result;
    } FC_LOG_AND_RETHROW() }

    optional<signed_block> dlt_block_log::head() const {
        detail::read_lock lock(my->mutex);
        return my->head; // return by value — safe against concurrent append()
    }

    uint32_t dlt_block_log::start_block_num() const {
        detail::read_lock lock(my->mutex);
        return my->_start_block_num;
    }

    uint32_t dlt_block_log::head_block_num() const {
        detail::read_lock lock(my->mutex);
        if (my->head.valid()) {
            return protocol::block_header::num_from_id(my->head_id);
        }
        return 0;
    }

    uint32_t dlt_block_log::num_blocks() const {
        detail::read_lock lock(my->mutex);
        if (!my->head.valid() || my->_start_block_num == 0) {
            return 0;
        }
        return protocol::block_header::num_from_id(my->head_id) - my->_start_block_num + 1;
    }

    void dlt_block_log::truncate_before(uint32_t new_start) { try {
        // Rolling truncation rewrites the whole retained suffix of the log. Doing that in
        // one pass under the log write lock blocked chainbase push_block for 15 s on the
        // production node on 29.12.2026 (22.12: 4.7 s) and cost a block slot: the
        // validator loop could not acquire its READ lock (wait_ms=2000). The rewrite is
        // therefore done in bounded slices and the log lock is released between slices,
        // so appends (LIB advance on every block) and reads only ever wait one slice.
        // The swap (close/rename/reopen) still happens under the lock and is short.
        //
        // The copied bytes are the stored blocks themselves: layout is
        //   [packed block][uint64 pos of this block] ... repeated, and the index is
        //   [uint64 start_block_num][uint64 pos]... So the suffix is a plain byte copy;
        // only every trailing 8-byte position field and every index entry is rebased by
        // the removed prefix length (no unpack/repack of 600k blocks).
        detail::write_lock lock(my->mutex);

        if (!my->head.valid() || my->_start_block_num == 0) return;

        uint32_t head_num = protocol::block_header::num_from_id(my->head_id);
        if (new_start <= my->_start_block_num) return;  // nothing to truncate
        if (new_start > head_num) return;                // would delete everything

        const uint32_t orig_start = my->_start_block_num;
        const uint64_t epoch = my->_epoch;
        const uint64_t base = my->get_block_pos(new_start);
        FC_ASSERT(base != dlt_block_log::npos);

        ilog("DLT block log: truncating, keeping blocks ${s}-${h}",
             ("s", new_start)("h", head_num));

        static constexpr uint32_t TRUNCATE_SLICE_BLOCKS = 16384;
        const std::string temp_block_path = my->block_path + ".tmp";
        const std::string temp_index_path = my->index_path + ".tmp";
        bool aborted = false;

        try {
            boost::filesystem::remove_all(temp_block_path);
            boost::filesystem::remove_all(temp_index_path);

            std::ofstream blocks, index;
            blocks.exceptions(std::ios::badbit | std::ios::failbit);
            index.exceptions(std::ios::badbit | std::ios::failbit);
            blocks.open(temp_block_path, std::ios::binary | std::ios::trunc);
            index.open(temp_index_path, std::ios::binary | std::ios::trunc);

            const uint64_t first = new_start;
            index.write(reinterpret_cast<const char*>(&first), sizeof(first));

            std::vector<char> buffer;  // write-combining buffer for the data file
            buffer.reserve(8 * 1024 * 1024);
            auto flush_buffer = [&]() {
                if (!buffer.empty()) {
                    blocks.write(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                    buffer.clear();
                }
            };

            uint32_t next = new_start;
            while (true) {
                if (my->_epoch != epoch || !my->head.valid() || my->_start_block_num != orig_start) {
                    // reset()/close()/open() ran while we were between slices: the source
                    // and target files are no longer what we started with. Drop the temps.
                    aborted = true;
                    break;
                }
                const uint32_t cur_head = protocol::block_header::num_from_id(my->head_id);
                if (next > cur_head) break;  // caught up: the swap below sees no appends

                const uint32_t slice_end = std::min<uint32_t>(
                    cur_head, next + (TRUNCATE_SLICE_BLOCKS - 1));
                const char* src = my->block_mapped_file.data();
                const uint64_t file_size = my->logical_block_size();
                uint64_t idx_off = detail::INDEX_HEADER_SIZE + sizeof(uint64_t) * (next - orig_start);
                for (uint32_t n = next; n <= slice_end; ++n, idx_off += sizeof(uint64_t)) {
                    const uint64_t pos = my->get_uint64(my->index_mapped_file, idx_off);
                    const uint64_t span_end = (n < cur_head)
                        ? my->get_uint64(my->index_mapped_file, idx_off + sizeof(uint64_t))
                        : file_size;
                    FC_ASSERT(pos >= base, "DLT block log: block ${n} lies before new start",
                              ("n", n)("pos", pos)("base", base));
                    FC_ASSERT(span_end > pos + sizeof(uint64_t) && span_end <= file_size,
                              "DLT block log: bad span for block ${n}",
                              ("n", n)("pos", pos)("end", span_end)("size", file_size));
                    const uint64_t keep = span_end - pos - sizeof(uint64_t);
                    const uint64_t new_pos = pos - base;
                    buffer.insert(buffer.end(), src + pos, src + pos + keep);
                    buffer.insert(buffer.end(), reinterpret_cast<const char*>(&new_pos),
                                  reinterpret_cast<const char*>(&new_pos) + sizeof(new_pos));
                    index.write(reinterpret_cast<const char*>(&new_pos), sizeof(new_pos));
                    if (buffer.size() >= 8 * 1024 * 1024)
                        flush_buffer();
                }
                next = slice_end + 1;

                // Let waiting appenders/readers in before the next slice.
                lock.unlock();
                std::this_thread::yield();
                lock.lock();
            }
            flush_buffer();
            blocks.close();
            index.close();
        } catch (...) {
            boost::filesystem::remove_all(temp_block_path);
            boost::filesystem::remove_all(temp_index_path);
            throw;
        }

        if (aborted) {
            boost::filesystem::remove_all(temp_block_path);
            boost::filesystem::remove_all(temp_index_path);
            wlog("DLT block log: truncation aborted — the log was reset while rewriting; will retry");
            return;
        }

        // Close originals
        my->close();

        // Swap files safely: rename originals to .bak first, then rename temps,
        // then remove backups. This way a crash at any point leaves recoverable files.
        std::string bak_block_path = my->block_path + ".bak";
        std::string bak_index_path = my->index_path + ".bak";
        boost::filesystem::remove_all(bak_block_path);
        boost::filesystem::remove_all(bak_index_path);
        boost::filesystem::rename(my->block_path, bak_block_path);
        boost::filesystem::rename(my->index_path, bak_index_path);
        boost::filesystem::rename(temp_block_path, my->block_path);
        boost::filesystem::rename(temp_index_path, my->index_path);
        boost::filesystem::remove_all(bak_block_path);
        boost::filesystem::remove_all(bak_index_path);

        // Reopen
        my->open(fc::path(my->block_path));

        ilog("DLT block log: truncation complete, now blocks ${s}-${h}",
             ("s", my->_start_block_num)("h", (my->head.valid() ? my->head->block_num() : 0)));
    } FC_CAPTURE_AND_RETHROW((new_start)) }

    void dlt_block_log::reset() { try {
        detail::write_lock lock(my->mutex);

        uint32_t old_start = my->_start_block_num;
        uint32_t old_end = my->head.valid() ? my->head->block_num() : 0;

        my->close();

        boost::filesystem::remove_all(my->block_path);
        boost::filesystem::remove_all(my->index_path);
        // Also remove stale temp/backup files
        boost::filesystem::remove_all(my->block_path + ".tmp");
        boost::filesystem::remove_all(my->index_path + ".tmp");
        boost::filesystem::remove_all(my->block_path + ".bak");
        boost::filesystem::remove_all(my->index_path + ".bak");

        my->open(fc::path(my->block_path));

        ilog("DLT block log: reset complete (was blocks ${s}-${h}, now empty)",
             ("s", old_start)("h", old_end));
    } FC_CAPTURE_AND_RETHROW() }

    bool dlt_block_log::verify_mapping() {
        detail::write_lock lock(my->mutex);
        bool was_stale = false;

        if (my->block_mapped_file.is_open()) {
            auto mapped = my->block_mapped_file.size();
            if (mapped != my->_logical_block_size) {
                wlog("DLT block log: verify_mapping() STALE block mapping "
                     "(mapped_size=${mapped}, logical_size=${logical}, resizes=${r}). Healing.",
                     ("mapped", mapped)("logical", my->_logical_block_size)
                     ("r", my->_resize_count));
                was_stale = true;
            }
        }
        if (my->index_mapped_file.is_open()) {
            auto mapped = my->index_mapped_file.size();
            if (mapped != my->_logical_index_size) {
                wlog("DLT block log: verify_mapping() STALE index mapping "
                     "(mapped_size=${mapped}, logical_size=${logical}, resizes=${r}). Healing.",
                     ("mapped", mapped)("logical", my->_logical_index_size)
                     ("r", my->_resize_count));
                was_stale = true;
            }
        }

        if (was_stale) {
            my->heal_if_stale();
        }
        return was_stale;
    }

    std::vector<uint32_t> dlt_block_log::verify_continuity() const {
        detail::read_lock lock(my->mutex);
        std::vector<uint32_t> gaps;

        if (!my->head.valid() || my->_start_block_num == 0) {
            return gaps;
        }

        uint32_t head_num = protocol::block_header::num_from_id(my->head_id);
        for (uint32_t n = my->_start_block_num; n <= head_num; ++n) {
            uint64_t pos = my->get_block_pos(n);
            if (pos == npos) {
                gaps.push_back(n);
                continue;
            }
            try {
                signed_block blk;
                my->read_block(pos, blk);
                if (blk.block_num() != n) {
                    gaps.push_back(n);
                }
            } catch (...) {
                gaps.push_back(n);
            }
        }
        return gaps;
    }

    bool dlt_block_log::is_consistent_with(uint32_t db_head_block_num) const {
        detail::read_lock lock(my->mutex);

        // If database is empty, any DLT state is acceptable.
        if (db_head_block_num == 0) {
            return true;
        }

        // Calculate number of blocks directly (cannot call num_blocks() — would deadlock).
        uint32_t dlt_blocks = 0;
        uint32_t dlt_head = 0;
        if (my->head.valid() && my->_start_block_num > 0) {
            dlt_head = protocol::block_header::num_from_id(my->head_id);
            dlt_blocks = dlt_head - my->_start_block_num + 1;
        }

        // Empty DLT log is fine (normal after fresh snapshot import).
        if (dlt_blocks == 0) {
            return true;
        }

        // CORRUPTION DETECTION: If DLT log has only 1 block but database has many,
        // the log was truncated/corrupted on crash (index/data reduced to a single entry).
        if (dlt_blocks == 1 && db_head_block_num > 1) {
            wlog("DLT block log CORRUPTED: only 1 block in log but database head is ${db_h}. "
                 "Log was truncated during crash.",
                 ("db_h", db_head_block_num));
            return false;
        }

        // DLT head should never exceed database head.
        if (dlt_head > db_head_block_num) {
            wlog("DLT block log CORRUPTED: log head ${dlt_h} is ahead of database head ${db_h}.",
                 ("dlt_h", dlt_head)("db_h", db_head_block_num));
            return false;
        }

        // DLT head is far behind database head with very few blocks:
        // indicates the log was partially wiped.
        // Threshold: if DB head is 1000+ blocks ahead but DLT has < 10 blocks, it's corrupted.
        if (db_head_block_num > dlt_head + 1000 && dlt_blocks < 10) {
            wlog("DLT block log CORRUPTED: only ${dlt_n} blocks (head=${dlt_h}) "
                 "but database head is ${db_h}.",
                 ("dlt_n", dlt_blocks)("dlt_h", dlt_head)("db_h", db_head_block_num));
            return false;
        }

        return true;
    }

    uint64_t dlt_block_log::resize_count() const {
        detail::read_lock lock(my->mutex);
        return my->_resize_count;
    }

} } // graphene::chain
