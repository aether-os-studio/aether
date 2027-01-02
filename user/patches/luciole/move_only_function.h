#pragma once

namespace std {
template <typename Result> struct move_only_invoke {
    template <typename Function, typename... Arguments>
    static Result call(Function &function, Arguments &&...arguments) {
        return function(static_cast<Arguments &&>(arguments)...);
    }
};

template <> struct move_only_invoke<void> {
    template <typename Function, typename... Arguments>
    static void call(Function &function, Arguments &&...arguments) {
        function(static_cast<Arguments &&>(arguments)...);
    }
};

template <typename Signature> class move_only_function;

template <typename Result, typename... Arguments>
class move_only_function<Result(Arguments...)> {
    struct callable {
        virtual ~callable() = default;
        virtual Result invoke(Arguments &&...) = 0;
    };

    template <typename Function> struct callable_model final : callable {
        Function function;

        explicit callable_model(Function &&value)
            : function(static_cast<Function &&>(value)) {}

        Result invoke(Arguments &&...arguments) override {
            return move_only_invoke<Result>::call(
                function, static_cast<Arguments &&>(arguments)...);
        }
    };

    callable *target = nullptr;

  public:
    move_only_function() = default;
    template <typename Function, typename = void>
    move_only_function(Function function)
        : target(new callable_model<Function>(
              static_cast<Function &&>(function))) {}

    move_only_function(move_only_function &&other) noexcept
        : target(other.target) {
        other.target = nullptr;
    }
    move_only_function &operator=(move_only_function &&other) noexcept {
        if (this != &other) {
            delete target;
            target = other.target;
            other.target = nullptr;
        }
        return *this;
    }
    move_only_function(const move_only_function &) = delete;
    move_only_function &operator=(const move_only_function &) = delete;
    ~move_only_function() { delete target; }

    explicit operator bool() const { return target != nullptr; }

    Result operator()(Arguments... arguments) {
        return target->invoke(static_cast<Arguments &&>(arguments)...);
    }
};
} // namespace std
