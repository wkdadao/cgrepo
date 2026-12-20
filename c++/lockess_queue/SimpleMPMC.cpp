template <typename T>
class MPMC
{
public:
    explicit MPMC(size_t capacity)
        : capacity_(capacity)
        , slots_(capacity)
    {
        if (capacity < 2 || (capacity & (capacity - 1)) != 0)
            throw std::invalid_argument("invalid capacity");

        for (size_t i = 0; i < capacity_; ++i)
        {
            slots_[i].seq.store(
                i, std::memory_order_relaxed);
        }
    }

    bool push(const T& val)
    {
        auto pos = writeSeq_.load(
            std::memory_order_relaxed);

        auto& slot = slots_[pos & (capacity_ - 1)];

        // Check availability
        if (slot.seq.load(std::memory_order_acquire) != pos)
            return false;

        // Reserve
        if (!writeSeq_.compare_exchange_strong(
                pos,
                pos + 1,
                std::memory_order_relaxed,
                std::memory_order_relaxed))
        {
            return false;
        }

        // Write
        slot.val = val;

        // Publish
        slot.seq.store(
            pos + 1,
            std::memory_order_release);

        return true;
    }

    bool pop(T& val)
    {
        auto pos = readSeq_.load(
            std::memory_order_relaxed);

        auto& slot = slots_[pos & (capacity_ - 1)];

        // Check availability
        if (slot.seq.load(std::memory_order_acquire) != pos + 1)
            return false;

        // Reserve
        if (!readSeq_.compare_exchange_strong(
                pos,
                pos + 1,
                std::memory_order_relaxed,
                std::memory_order_relaxed))
        {
            return false;
        }

        // Read
        val = slot.val;

        // Recycle
        slot.seq.store(
            pos + capacity_,
            std::memory_order_release);

        return true;
    }

private:
    const size_t capacity_;

    alignas(64) std::atomic<size_t> writeSeq_{0};
    alignas(64) std::atomic<size_t> readSeq_{0};

    struct Slot
    {
        std::atomic<size_t> seq{0};
        T val;
    };

    alignas(64) std::vector<Slot> slots_;
};