#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>

namespace graphene { namespace plugins { namespace json_rpc {

    /**
     * Runs the elements of a JSON-RPC batch one after another: element i+1 starts when
     * element i has called its `done`, inline or later from another thread.
     *
     * A handler that answers inline does not start the next element from inside its own
     * call: it leaves a note and the loop that dispatched it picks the next one up. The
     * stack therefore stays flat for any batch size (the batch used to be a chain of
     * nested std::function copies, N frames deep and O(N^2) to build, with no size cap).
     */
    /**
     * A method that keeps answering after its first reply (a subscription). A batch element
     * answers exactly once: inside a batch every later answer would re-send the whole batch
     * reply, and the subscription would never see the disconnect that retires it. Such a
     * method is refused inside a batch before it runs, so nothing is registered.
     */
    inline bool answers_more_than_once(const std::string &method) {
        return method == "set_block_applied_callback";
    }

    class batch_runner final : public std::enable_shared_from_this<batch_runner> {
    public:
        using dispatch_type = std::function<void(std::size_t index, std::function<void()> done)>;

        static void run(std::size_t count, dispatch_type dispatch, std::function<void()> finish) {
            std::shared_ptr<batch_runner> self(new batch_runner(count, std::move(dispatch), std::move(finish)));
            self->step();
        }

    private:
        batch_runner(std::size_t count, dispatch_type dispatch, std::function<void()> finish)
            : _count(count), _dispatch(std::move(dispatch)), _finish(std::move(finish)) {
        }

        void step() {
            // Whoever raises the counter from zero owns the loop. Everyone else (an inline
            // answer, or another thread answering while the loop is still unwinding from
            // the dispatch) only leaves the note.
            if (_pending.fetch_add(1) != 0) {
                return;
            }
            do {
                if (_next == _count) {
                    _finish();
                    return;
                }
                auto self = shared_from_this();
                _dispatch(_next++, [self] { self->step(); });
            } while (_pending.fetch_sub(1) != 1);
        }

        const std::size_t _count;
        const dispatch_type _dispatch;
        const std::function<void()> _finish;
        std::size_t _next = 0;
        std::atomic<int> _pending{0};
    };

} } } // graphene::plugins::json_rpc
