#ifndef MY_LIST_H_
#define MY_LIST_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>


#include "../src/my_list_base.h"

// ============================================================
// 锁策略
// ============================================================

/// @brief 无锁策略：不做任何同步
/// 适用场景：
///   - 单线程访问
///   - 外部已有同步保证（如 IRQ 关中断、FreeRTOS 临界区）
///   - 明确不需要跨线程安全
/// @warning 使用此策略时，容器不再线程安全。
///          多线程访问会导致数据竞争和未定义行为。
struct NoLock {
    void lock() noexcept {}
    void unlock() noexcept {}
};

// ============================================================
// MyList模板
// ============================================================
/// @brief 固定容量、FIFO 对象池（双向索引链表实现）
/// 【线程安全】
///   由第三个模板参数 LockPolicy 决定：
///     - std::mutex（默认）：所有公共方法线程安全
///     - NoLock：无同步，单线程或外部同步下使用
///     - 自定义策略：需满足 BasicLockable（lock/unlock）
/// 【状态模型】
///   每个槽位有三种状态：
///     free     在 free_ 链上，未构造
///     reserved 被摘出，正在锁外构造 / 消费 / 析构，不在任何链上
///     used     在 used_ 链上，已构造
///   不变量：
///     free_.size + used_.size + reserved_ == Capacity
///     size() = used_.size + reserved_
///     full() = (free_.size == 0)
/// 【并发契约】（仅 LockPolicy 提供同步时有效）
///   - for_each / last / erase_if / erase_until 的回调在锁内执行，
///     必须 noexcept、快速、不重入
///   - consume / consume_front / construct 的回调在锁外执行，
///     允许慢、阻塞、IO、再次访问本容器
///   - 【所有消费回调只有一种语义】返回 true = 重排（该节点不析构，
///     回到 used_ 尾部，下一轮还会被消费）；返回 false = 消费完
///     （析构，槽位归还 free_）。"重排到哪"由入口决定，回调不必关心：
///       consume       整批摘出 → 逐个处理 → 重排的回队尾（全程 2 次加锁）
///       consume_front 只摘一个 → 处理 → 重排的回队尾（每节点 2 次加锁）
///   - 重排的节点在回调返回后、挂回 used_ 之前仍处于 reserved_，
///     这段时间它对 clear / erase_if / for_each 同样不可见 ——
///     即 Clear 之后它还会再跑一轮，Clear 不是停止自循环的手段
///   - erase_if / erase_until 是"删除"，回调是谓词，不参与去留决策、
///     不产生重排；别把它们的 bool 当成消费回调的 bool
///   - 所有销毁操作只处理 used_ 节点，不碰 reserved_ 节点
///   - 析构 ~MyList() 的前置条件：reserved_ == 0
/// 【API 分层】
///   状态查询      size / used_size / reserved_size / empty / full /
///                free_size / capacity
///   生产          emplace_back / construct
///   短消费        pop_front
///   长耗时消费    consume / consume_front（回调返回 bool，true = 重排）
///   锁内访问      for_each / last
///   锁内销毁      erase_if / erase_until / clear
/// 【异常安全】
///   - 除 emplace_back / construct 外，其余方法均 noexcept
///   - emplace_back 要求 T 从 Args 构造 noexcept
///   - construct    要求 fn 是 noexcept，且 fn 内部保证构造成功
///   - pop_front    要求 T 移动赋值 noexcept
///   - for_each / last / erase_if / erase_until 要求回调与析构 noexcept
///   - consume / consume_front 要求回调返回 bool 且 noexcept，析构 noexcept
template<typename T, std::int16_t Capacity, typename LockPolicy = std::mutex>
class MyList : private ListBase {
    static_assert(Capacity > 0, "Capacity must be greater than 0");
    static_assert(Capacity <= 32767, "Capacity must fit in Index/Size");

public:
    using Index = std::int16_t;
    using Size  = std::int16_t;
    using Lock  = LockPolicy;

private:
    /// @brief 节点：NodeBase 作为第一个基类，保证偏移 0
    struct Node : NodeBase {
        alignas(T) std::byte storage[sizeof(T)];
    };

    using Guard = std::lock_guard<LockPolicy>;

    std::array<Node, Capacity> nodes_;
    List used_;
    List free_;
    Size reserved_ = 0;
    mutable LockPolicy mtx_;

    // ============================================================
    // 链表操作：转调非模板基类
    // ============================================================

    NodeView view() noexcept {
        return NodeView{ nodes_.data(), sizeof(Node) };
    }

    void init_free_list_unlocked() noexcept {
        ListBase::init_free_list(free_, view(), Capacity);
        used_.head = -1;
        used_.tail = -1;
        used_.size = 0;
    }

    Index pop_free_unlocked() noexcept {
        return ListBase::pop_unlocked(free_, view());
    }

    void push_free_unlocked(Index idx) noexcept {
        ListBase::push_unlocked(free_, view(), idx);
    }

    Index pop_used_unlocked() noexcept {
        return ListBase::pop_unlocked(used_, view());
    }

    void push_back_unlocked(List& list, Index idx) noexcept {
        ListBase::push_unlocked(list, view(), idx);
    }

    void unlink_unlocked(List& list, Index idx) noexcept {
        ListBase::unlink_unlocked(list, view(), idx);
    }

    void splice_unlocked(List& dst, List& src) noexcept {
        ListBase::splice_unlocked(dst, src, view());
    }

    // ============================================================
    // 对象访问（依赖 T）
    // ============================================================

    T* object_ptr(Index i) noexcept {
        return std::launder(reinterpret_cast<T*>(&nodes_[i].storage));
    }
    const T* object_ptr(Index i) const noexcept {
        return std::launder(reinterpret_cast<const T*>(&nodes_[i].storage));
    }

public:
    // ============================================================
    // 构造 / 析构
    // ============================================================

    MyList() noexcept {
        init_free_list_unlocked();
    }

    ~MyList() { clear(); }

    MyList(const MyList&)            = delete;
    MyList& operator=(const MyList&) = delete;
    MyList(MyList&&)                 = delete;
    MyList& operator=(MyList&&)      = delete;

    // ============================================================
    // 状态查询
    // ============================================================

    [[nodiscard]] Size size() const noexcept {
        Guard lock(mtx_);
        return static_cast<Size>(used_.size + reserved_);
    }

    [[nodiscard]] Size used_size() const noexcept {
        Guard lock(mtx_);
        return used_.size;
    }

    [[nodiscard]] Size reserved_size() const noexcept {
        Guard lock(mtx_);
        return reserved_;
    }

    [[nodiscard]] bool empty() const noexcept {
        Guard lock(mtx_);
        return used_.size == 0;
    }

    [[nodiscard]] bool full() const noexcept {
        Guard lock(mtx_);
        return free_.size == 0;
    }

    [[nodiscard]] Size free_size() const noexcept {
        Guard lock(mtx_);
        return free_.size;
    }

    [[nodiscard]] static constexpr Size capacity() noexcept { return Capacity; }

    // ============================================================
    // 生产
    // ============================================================

    /// @brief 尾部原地构造
    ///        锁内摘槽并计入 reserved_，锁外构造，锁内挂入 used_
    /// @return 池已满返回 false
    /// @note 构造在锁外执行，允许慢。要求 T 从 Args 构造 noexcept。
    template<typename... Args>
    bool emplace_back(Args&&... args) {
        static_assert(std::is_nothrow_constructible_v<T, Args...>,
                      "T must be nothrow constructible from Args");

        Index idx;
        {
            Guard lock(mtx_);
            idx = pop_free_unlocked();
            if (idx == -1) return false;
            ++reserved_;
        }

        new (object_ptr(idx)) T(std::forward<Args>(args)...);

        {
            Guard lock(mtx_);
            --reserved_;
            push_back_unlocked(used_, idx);
        }
        return true;
    }

    /// @brief 在尾部空槽上执行调用方提供的构造逻辑
    ///        锁内摘槽并计入 reserved_，锁外执行 fn，锁内挂入 used_
    /// @param fn 接受一个 T* 槽位指针，应在其中构造对象；必须 noexcept
    /// @return 池已满返回 false
    /// @note 用于构造派生类型（T 的派生类），emplace_back 无法覆盖此场景。
    ///       fn 在锁外执行，允许慢。fn 必须保证在其上成功构造 T，
    ///       否则槽位会永久悬浮（reserved_ 无法回滚）。
    template<typename Construct>
    bool construct(Construct fn) {
        static_assert(std::is_nothrow_invocable_v<Construct, T*>,
                      "Construct must be nothrow invocable with T*");

        Index idx;
        {
            Guard lock(mtx_);
            idx = pop_free_unlocked();
            if (idx == -1) return false;
            ++reserved_;
        }

        fn(object_ptr(idx));

        {
            Guard lock(mtx_);
            --reserved_;
            push_back_unlocked(used_, idx);
        }
        return true;
    }

    // ============================================================
    // 短消费
    // ============================================================

    /// @brief 头部弹出：移动赋值到 out，析构元素，归还槽位
    /// @return 队列为空返回 false
    /// @note 整体在锁内完成，移动赋值与析构必须 noexcept 且快。
    ///       若需要长耗时处理，请用 consume / consume_front。
    [[nodiscard]] bool pop_front(T& out) {
        static_assert(std::is_nothrow_move_assignable_v<T>,
                      "T must be nothrow move assignable");
        static_assert(std::is_nothrow_destructible_v<T>,
                      "T must be nothrow destructible");
        Guard lock(mtx_);
        Index idx = pop_used_unlocked();
        if (idx == -1) return false;
        out = std::move(*object_ptr(idx));
        object_ptr(idx)->~T();
        push_free_unlocked(idx);
        return true;
    }

    // ============================================================
    // 锁内访问
    // ============================================================

    /// @brief 按 FIFO 顺序遍历 used_ 中的所有元素，对每个元素调用 fn
    /// @return 若 fn 返回 false 则提前终止遍历
    /// @note 回调在锁内执行，必须 noexcept、快速、不重入本容器。
    ///       非 const 版本：回调接受 T&，可修改元素。
    template<typename F>
    void for_each(F&& fn) noexcept {
        static_assert(std::is_nothrow_invocable_r_v<bool, F&, T&>,
                      "F must be nothrow invocable with T&, returning bool");
        Guard lock(mtx_);
        for (Index i = used_.head; i != -1; i = nodes_[i].next) {
            if (!fn(*object_ptr(i))) return;
        }
    }


    /// @brief 锁内访问 used_ 尾部节点
    /// @return 队列为空返回 false；否则调用 fn(*tail) 并返回 true
    /// @note 回调在锁内执行，必须 noexcept、快速、不重入本容器。
    ///       回调接受 T&，可修改尾部元素。
    template<typename F>
    [[nodiscard]] bool last(F&& fn) noexcept {
        static_assert(std::is_nothrow_invocable_r_v<void, F&, T&>,
                      "F must be nothrow invocable with T&");
        Guard lock(mtx_);
        if (used_.tail == -1) return false;
        fn(*object_ptr(used_.tail));
        return true;
    }

    // ============================================================
    // 长耗时消费：批量
    // ============================================================

    /// @brief 消费调用时刻 used_ 中的所有元素
    ///        内部：锁内 O(1) 整体摘出 → 锁外逐个处理并分流 → 锁内 O(1) 归还
    /// @param fn 处理节点；返回 true = 重排（不析构，追加到 used_ 尾部，
    ///           下一轮还会被消费）；返回 false = 消费完（析构并归还 free_）
    /// @return 本次被重排（返回 true）的节点数；0 表示全部消费干净
    /// @note 与 consume_front 的回调语义完全一致，区别只在摘出粒度：
    ///       - consume        一次性摘出整批，处理期间 used_ 对
    ///                        clear / erase_if / for_each 不可见
    ///       - consume_front  逐节点，只有正在处理的那一个不可见
    ///       回调在锁外执行，允许慢、阻塞、IO、再次访问本容器
    ///       （但不能递归调用 consume）。回调接受 T&。
    ///       重排的节点保持彼此原有的相对顺序，并排在"处理期间新入队"的
    ///       节点之后。恒返回 true 会让本函数永远返回 > 0，调用方必须自带
    ///       退出条件，否则就是死循环。
    template<typename Consumer>
    Size consume(Consumer fn) noexcept {
        static_assert(std::is_nothrow_invocable_r_v<bool, Consumer&, T&>,
                      "Consumer must be nothrow invocable with T& and return "
                      "bool (true = requeue, false = consume)");
        static_assert(std::is_nothrow_destructible_v<T>,
                      "T must be nothrow destructible");

        List all;
        {
            Guard lock(mtx_);
            detach_all_locked(all);
        }
        const Size total = all.size;
        if (total == 0) return 0;

        // 锁外：一次遍历，按回调返回值分流。push 会改写节点的 next，
        // 所以必须先存 next 再分流（同 detach_if_locked 的手法）。
        Index i = all.head;
        all = List{};              // 节点已在本函数内逐一接管，清掉原链

        List keep;                 // true ：保持存活，待挂回 used_ 尾
        List dead;                 // false：已析构，待归还 free_
        while (i != -1) {
            const Index next = nodes_[i].next;
            if (fn(*object_ptr(i))) {
                push_back_unlocked(keep, i);
            } else {
                object_ptr(i)->~T();
                push_back_unlocked(dead, i);
            }
            i = next;
        }

        const Size requeued = keep.size;
        {
            Guard lock(mtx_);
            reserved_ -= total;    // 全部节点都已落地：要么 free_，要么 used_
            splice_unlocked(free_, dead);
            splice_unlocked(used_, keep);   // 重排：追加到队尾
        }
        return requeued;
    }

    // ============================================================
    // 长耗时消费：逐节点
    // ============================================================

    /// @brief 消费 used_ 头部一个节点：锁内摘出 → 锁外处理 → 按回调返回值
    ///        决定"重排回队尾"还是"析构并归还槽位"
    /// @param fn 处理节点；返回 true = 重排（不析构，挂回 used_ 尾部，
    ///           下一轮还会被消费）；返回 false = 消费完（析构并归还 free_）
    /// @return used_ 为空返回 false
    /// @note 与 consume 的回调语义完全一致（true = 重排），区别只在摘出粒度：
    ///       - consume        一次性摘出整批，处理期间 used_ 对
    ///                        clear / erase_if / for_each 不可见
    ///       - consume_front  逐节点，只有正在处理的那一个对
    ///                        clear / erase_if / for_each 不可见
    ///       重排语义下 fn 恒返回 true 会让本函数永远返回 true（节点挂回队尾、
    ///       下一轮又被摘出来），调用方必须自带退出条件，否则就是死循环。
    ///       重排不释放对象：arg / 内联数据原样保留，析构推迟到真正 drop。
    ///       fn 与析构必须 noexcept。回调接受 T&。
    template<typename Consumer>
    bool consume_front(Consumer fn) noexcept {
        static_assert(std::is_nothrow_invocable_r_v<bool, Consumer&, T&>,
                      "Consumer must be nothrow invocable with T& and return "
                      "bool (true = requeue, false = consume)");
        static_assert(std::is_nothrow_destructible_v<T>,
                      "T must be nothrow destructible");

        Index idx;
        {
            Guard lock(mtx_);
            idx = pop_used_unlocked();
            if (idx == -1) return false;
            ++reserved_;
        }

        // 锁外处理：去留由回调返回值决定
        const bool requeue = fn(*object_ptr(idx));
        if (!requeue) object_ptr(idx)->~T();

        {
            Guard lock(mtx_);
            --reserved_;
            if (requeue) {
                // 重排：不析构，挂回 used_ 尾部，让其它节点先跑（轮转）
                push_back_unlocked(used_, idx);
            } else {
                push_free_unlocked(idx);
            }
        }
        return true;

    }

    // ============================================================
    // 锁内销毁
    // ============================================================

    /// @brief 从队头开始销毁节点，直到谓词返回 true（命中节点保留）或队列为空
    /// @param stop 停止谓词：true = "停在这里"，该节点及其后全部保留
    /// @return 被销毁的节点数
    /// @note 这是"有界删除"，不是消费回调 —— 谓词只回答"能不能停"，
    ///       既不决定节点去留，也不产生重排，因此不受 consume 的
    ///       "true = 重排"约定约束。谓词在锁内执行、接受 const T&，
    ///       必须 noexcept、快、不重入本容器；析构在锁外执行。
    template<typename Predicate>
    Size erase_until(Predicate stop) noexcept {
        static_assert(std::is_nothrow_invocable_r_v<bool, Predicate&, const T&>,
                      "Predicate must be nothrow invocable with const T& "
                      "returning bool");
        static_assert(std::is_nothrow_destructible_v<T>,
                      "T must be nothrow destructible");

        List removed;
        {
            Guard lock(mtx_);
            while (used_.head != -1) {
                const Index i = used_.head;
                if (stop(*object_ptr(i))) break;   // 命中：保留它及之后全部
                push_back_unlocked(removed, pop_used_unlocked());
            }
            if (removed.size == 0) return 0;
            reserved_ += removed.size;
        }

        for (Index i = removed.head; i != -1; i = nodes_[i].next) {
            object_ptr(i)->~T();
        }

        const Size removed_size = removed.size;
        {
            Guard lock(mtx_);
            reserved_ -= removed_size;
            splice_unlocked(free_, removed);
        }
        return removed_size;
    }

    /// @brief 移除所有满足谓词的元素
    /// @return 被移除的元素数量
    /// @note 谓词在锁内执行，必须 noexcept 且快，接受 const T&。
    ///       析构在锁外执行，允许慢。
    template<typename Predicate>
    Size erase_if(Predicate pred) noexcept {
        static_assert(std::is_nothrow_invocable_r_v<bool, Predicate&, const T&>,
                      "Predicate must be nothrow invocable with const T& returning bool");

        return erase_impl([&](List& dst) noexcept {
            return detach_if_locked(dst, pred);
        });
    }

    /// @brief 清空 used_ 中的所有元素
    /// @note 析构在锁外执行，允许慢。
    ///       不处理 reserved_ 节点。清空后 size() 可能不为 0。
    void clear() noexcept {
        erase_impl([this](List& dst) noexcept {
            return detach_all_locked(dst);
        });
    }

    /// @brief 尝试整理 free 链（提高缓存命中率），重置为 0→1→...→N-1
    /// @note 不移动任何对象，仅重写每个 Node 的 prev/next。
    ///       仅在 free_.size == Capacity（池全空）时生效，否则直接返回。
    ///       原因：在执行多次条件删除等移动操作后，链的缓存命中会下降。
    void try_compact() noexcept {
        Guard lock(mtx_);
        if (free_.size == Capacity) {
            init_free_list_unlocked();
        }
    }

private:
    // ============================================================
    // 内部辅助：擦除骨架
    // ============================================================

    template<typename Detach>
    Size erase_impl(Detach detach) noexcept {
        static_assert(std::is_nothrow_destructible_v<T>,
                      "T must be nothrow destructible");

        List removed;
        {
            Guard lock(mtx_);
            if (detach(removed) == 0) return 0;
        }

        auto size = removed.size;
        destroy_list_unlocked(removed, [](T&) noexcept {});

        {
            Guard lock(mtx_);
            reclaim_locked(removed);
        }
        return size;
    }

    Size detach_all_locked(List& dst) noexcept {
        dst = used_;
        used_ = List{};
        reserved_ += dst.size;
        return dst.size;
    }

    template<typename Predicate>
    Size detach_if_locked(List& dst, Predicate pred) noexcept {
        Size count = 0;
        Index i = used_.head;
        while (i != -1) {
            Index next = nodes_[i].next;
            if (pred(*object_ptr(i))) {
                unlink_unlocked(used_, i);
                push_back_unlocked(dst, i);
                ++count;
            }
            i = next;
        }
        if (count > 0) reserved_ += count;
        return count;
    }

    template<typename F>
    void destroy_list_unlocked(List& list, F&& pre_destroy) noexcept {
        for (Index i = list.head; i != -1; i = nodes_[i].next) {
            pre_destroy(*object_ptr(i));
            object_ptr(i)->~T();
        }
    }

    void reclaim_locked(List& lst) noexcept {
        reserved_ -= lst.size;
        splice_unlocked(free_, lst);
    }
};

// ============================================================
// 便捷别名
// ============================================================

/// @brief 线程安全版本（内部互斥锁）
template<typename T, std::int16_t Capacity>
using ThreadSafeList = MyList<T, Capacity, std::mutex>;

/// @brief 无锁版本（调用方保证无并发）
template<typename T, std::int16_t Capacity>
using UnsafeList = MyList<T, Capacity, NoLock>;

#endif  // MY_LIST_H_