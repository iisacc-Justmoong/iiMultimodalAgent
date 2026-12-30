#pragma once
#include <cstddef>
#include <utility>
#include <variant>

namespace iiMultimodalAgent::agent::detail {
// Both the durable Engine and its in-memory compatibility API use this exact scheduler.
// A model turn consumes one unit. Dispatch, approval resumption and a plugin's dependent
// proposal never regenerate the preceding turn. A terminal result may be a suspension.
enum class Next { model, tools };
template <class Result> using Transition = std::variant<Next, Result>;

/// Advances an exclusively owned conversation. The caller supplies all policies, operations
/// and terminal values. No callbacks are retained. Exceptions unwind to the owning session.
template <class Result, class Stopped, class Limit, class Generate, class Dispatch>
Result runTurns(std::size_t& count, std::size_t maximum, Next phase, Stopped stopped, Limit limit,
                Generate generate, Dispatch dispatch) {
    for (;;) {
        if (auto terminal = stopped())
            return std::move(*terminal);
        if (phase == Next::model && count >= maximum)
            return limit();
        auto transition = phase == Next::model ? generate(++count) : dispatch(count);
        if (auto* terminal = std::get_if<Result>(&transition))
            return std::move(*terminal);
        phase = std::get<Next>(transition);
    }
}
} // namespace iiMultimodalAgent::agent::detail
