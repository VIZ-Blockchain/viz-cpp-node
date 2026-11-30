#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>

namespace graphene { namespace plugins { namespace prediction_market_api {

    // Chainbase allocates market IDs consecutively. Bound the allocations at a given
    // head time by surviving neighbours, including markets whose metadata already exists.
    // Missing neighbours widen the interval. Only an exact count proves the ordinal.
    struct market_id_span {
        int64_t first;
        int64_t past_last;

        template<typename Ops, typename Visit>
        void visit_creates(const Ops& creates, Visit visit) const {
            if (past_last < first || uint64_t(past_last - first) != creates.size()) return;
            int64_t id = first;
            for (const auto& op : creates) visit(id++, op);
        }
    };

    template<typename Iterator, typename Missing>
    std::map<uint32_t, market_id_span> missing_market_spans(
            Iterator it, Iterator end, int64_t next_id, Missing missing) {
        std::map<uint32_t, market_id_span> spans;
        int64_t first = 0;
        while (it != end) {
            const auto created = it->created_time;
            bool needs_meta = false;
            int64_t last;
            do {
                needs_meta = needs_meta || missing(*it);
                last = it->id._id;
                ++it;
            } while (it != end && it->created_time == created);
            if (needs_meta) {
                const int64_t past_last = it == end ? next_id : it->id._id;
                spans.emplace(created.sec_since_epoch(), market_id_span{first, past_last});
            }
            first = last + 1;
        }
        return spans;
    }

    // Resolution and no-contest change result_expiration. Only use immutable fields here.
    template<typename Market, typename Operation, typename Time>
    bool backfill_market_matches(const Market& m, const Operation& op, Time created) {
        return m.created_time == created && m.creator == op.creator &&
               m.market_type == op.market_type && m.outcome_count == op.outcomes.size() &&
               m.betting_expiration == op.betting_expiration &&
               std::equal(m.url.begin(), m.url.end(), op.url.begin(), op.url.end());
    }

    template<typename MarketId, typename Labels, typename Iterator>
    bool backfill_outcomes_match(MarketId mid, const Labels& labels, Iterator row, Iterator end) {
        for (std::size_t i = 0; i < labels.size(); ++i, ++row) {
            if (row == end || row->market != mid || row->outcome_index != i) return false;
            const auto& label = labels[i];
            if (!std::equal(label.begin(), label.end(), row->label.begin(), row->label.end())) return false;
        }
        return true;
    }

} } }
