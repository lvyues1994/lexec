# lexec 设计

## 定位

lexec 用 C++17 实现 C++26 最终版 `std::execution` 的接口。用户写 `namespace ex = lexec;` 的代码读起来与 `std::execution` 一致，将来把 `lexec::` 换成 `std::execution::` 即可迁移。

两条性能承诺都以测试验证：

- **零堆分配**：默认路径上整条管道不做堆分配。
- **零拷贝**：
  - 同步路径上值既不拷贝也不移动，只转发引用；
  - 跨越异步边界（切换线程、等待兄弟任务、`let_*` 的后继）时，值移动一次存入 operation state，之后以引用交给后续步骤；
  - 拷贝只在用户明确要求时发生，例如对左值 sender 多次 `connect`。

## 已确定的决定

- **编译器**：GCC 10+ / Clang 12+ 与 MSVC（Visual Studio 2022）。MSVC 的全部源文件已在 Compiler Explorer 的 MSVC 19.44 上以 CI 的 Debug、Release、无异常三种选项编译通过；链接和测试运行仍以 Windows CI 为准。
- **算法实现方式**：从一开始就基于 `basic_sender` 框架。
- **异常**：同时支持开启异常和 `-fno-exceptions` 两种构建。关闭异常时，所有用户函数按不会抛出处理，完成签名里不出现 `set_error_t(std::exception_ptr)`，也不生成 try/catch。
- **功能范围**：C++26 最终版 `std::execution`，加上 stdexec 的常用扩展 `static_thread_pool`、`when_any`、`any_sender_of`。
- **优先的性能场景**：CPU 数据并行，以及低延迟任务调度。异步 IO 集成不在本轮范围内。
- **测试与基准**：doctest + nanobench，都通过 FetchContent 引入，只用于测试和基准目标。
- **执行策略**：`bulk` 系列接受的 `seq` / `par` / `par_unseq` / `unseq` 取自 `<execution>`，与 `std::execution` 的策略是同一类型；标准库没有提供时（`__cpp_lib_execution` 未定义，或 `unseq` 所需的 C++20），lexec 定义同名的替代类型，定义 `LEXEC_NO_STD_EXECUTION_POLICY` 可强制使用替代类型。代价：
  - 每个包含 lexec 的编译单元多出约 0.3 s（见 `docs/baselines.md`）；
  - 装有 TBB 头文件时，libstdc++ 以 TBB 实现 `<execution>`，这时即使只包含该头文件，未优化的程序也要链接 TBB。CMake 在配置时检测这种情况，并让 `lexec::lexec` 链接 `TBB::tbb`；不用 CMake 的用户需要自己链接 TBB。

## C++17 的约束与补偿

C++17 是这个模型能成立的最低标准，因为有**保证拷贝消除**：`connect()` 返回的 operation state 不可移动，只有从 C++17 起才能以纯右值直接构造在父 operation state 的成员里。

- **没有 concepts**：用检测惯用法加 `constexpr bool` 变量模板（`is_sender_v`、`is_receiver_of_v`）约束，在 `connect` / `sync_wait` 入口用 `static_assert` 给出可读的报错。
- **没有 `std::stop_token`**：自行实现 `inplace_stop_source/token/callback` 和 `never_stop_token`。
- **没有 consteval 和 constexpr 异常**：completion signatures 在类型层面用 `decltype` 计算。
- **没有协程**：lexec 不使用 C++20 协程。协程支持建在 co2（C++14 无栈协程库，协议与 C++20 协程同形）之上：核心库只含与协程无关的 `affine` 和 `task_scheduler`；`task`、`as_awaitable` 等放在需要 co2 的可选头文件里，见「协程桥」和实施计划的阶段 6。
- **`[[no_unique_address]]` 是 C++20 特性**：GCC 和 Clang 在 C++17 模式下作为扩展支持，统一封装为 `LEXEC_NO_UNIQUE_ADDRESS`。Clang 18 在嵌套聚合初始化含这种空成员的类型时会崩溃，所以 `detail::tuple` 对空元素改用空基类优化，只有通过构造函数初始化的成员才使用这个宏。保证拷贝消除不适用于 `[[no_unique_address]]` 成员和基类子对象，所以框架只对空的算法状态使用这个宏；不可移动的状态（如 `let_*` 的状态）以普通成员从 prvalue 原地构造。存放子操作的 `inner_ops` 使用 `LEXEC_IMMOVABLE_NO_UNIQUE_ADDRESS`：MSVC 在 `/O2` 下对这种原地构造的 `[[msvc::no_unique_address]]` 成员会写出对象边界（C4789），所以该宏在 MSVC 上为空。MSVC 19.44 还有一个布局错误：类有非空基类、且第一个成员是 `[[msvc::no_unique_address]]` 的空成员时，其后的成员会被放在偏移 0，与基类重叠，Debug 和 Release 都如此；所以派生类里这类成员不放在最前面。

## 分层架构

依赖严格自上而下，下层不知道上层存在。

1. **基础设施（`detail`）**：配置宏、类型列表元编程、精简 tuple、`manual_variant`（不可移动对象的原地构造）。
2. **协议核心**：
   - 完成函数 `set_value` / `set_error` / `set_stopped`；
   - 定制点对象 `connect` / `start` / `get_env`；
   - 模拟的概念 `sender`、`receiver_of`、`operation_state`、`scheduler`；
   - `completion_signatures` 及其变换工具；
   - `transform_sender` 与 domain 分派：`connect` 和带环境的签名计算都作用于变换后的 sender。
3. **环境与取消**：`env` / `prop`，查询 `get_stop_token`、`get_scheduler`、`get_allocator`、`get_completion_scheduler<Tag>`、`get_domain`、`get_completion_domain<Tag>`，以及 stop token 家族。
4. **sender 框架**：
   - `basic_sender<Tag, Data, Children...>`，每个算法只写钩子：`get_completion_signatures`、`get_attrs`、`get_env`、`get_state`、`start`、`complete`；需要自己管理子操作的算法（如 `let_*`）把 `connects_children` 设为 `false`，在状态里连接子 sender；
   - 管道适配器闭包，以及以额外参数作为 sender 数据的适配器（`then`、`let_*`、`write_env` 等）。

   每个 sender 都能拆成「标签、数据、子 sender」，线程池等后端替换算法（如 `bulk`）依赖这个结构。
5. **算法**：工厂、适配器、消费者、async_scope。
6. **执行资源**：`inline_scheduler`、`run_loop`、`static_thread_pool`，之后是可替换后端的 `parallel_scheduler`。这是唯一包含需要编译的运行时代码的一层，放在抽象接口之后（冷路径）；热路径全部静态分派。

第 1–3 层是地基，在任何算法之前稳定下来。类型擦除（`any_sender_of`）和 C++20 协程桥放在最后，作为可选的边界工具。

## 核心协议

形状与 C++26 一致：

```cpp
namespace ex = lexec;

struct my_receiver {
    using receiver_concept = ex::receiver_t;
    void set_value(int v) && noexcept;
    void set_stopped() && noexcept;
    auto get_env() const noexcept -> my_env;
};

template <class Rcvr>
struct my_op {
    using operation_state_concept = ex::operation_state_t;
    my_op(my_op &&) = delete;
    void start() & noexcept;
    Rcvr rcvr;
};

struct my_sender {
    using sender_concept = ex::sender_t;
    using completion_signatures =
        ex::completion_signatures<ex::set_value_t(int), ex::set_stopped_t()>;

    template <class Rcvr>
    auto connect(Rcvr rcvr) && -> my_op<Rcvr>;
    auto get_env() const noexcept -> my_attrs;
};
```

签名依赖环境的 sender 声明 `template <class Self, class... Env> static auto get_completion_signatures() -> completion_signatures<...>;`，只有声明，供 `decltype` 使用。

`transform_sender(sndr, env)` 先在完成域做 `set_value_t` 变换，再把实际结果交给启动域做 `start_t` 变换。这里的完成域是 `get_completion_domain<>`，即算法做事的地方，默认是它成功完成的域；`on(sch, sndr)`、`starts_on` 取 `sch` 的域，`let_*`、`upon_error`、`upon_stopped` 取前驱以其处理的方式完成时的域（cplusplus/sender-receiver#355、#380）。这个查询不转发，适配器也不向子任务询问它：适配器不会因为子任务在别处做事就到那里找定制。每步优先用域的定制，否则用算法标签的定制。命中就调用一次，哪怕只把 `just(1)` 换成同型的 `just(42)`，或返回另一个对象的引用。忽略 cv/ref 后同型就结束**当前阶段**；异型则在本阶段继续，完成域随新 sender 重查，启动域由环境决定。

带环境的完成签名和 `connect` 都按最终结果的类型和引用类别分派。`connect` 在中间临时量销毁前连接；公开变换只在左值输入且全程通过引用传递时才返回左值引用。`noexcept` 计入所有命中的步骤，以及公开返回值所需的复制或移动。

自定义域只需定义要接管的重载，不必继承 `default_domain`。若继承或用 `using` 引入它的通用重载，库不能仅凭结果同型断定可以跳过调用，右值可能在每个阶段多移动一次。定制若要公开返回不可复制对象的借用引用，请从存活的左值开始变换。

不变量（测试中由 `checked_receiver` 检查）：

1. **惰性**：`start()` 之前什么都不做。
2. **恰好完成一次**：每个启动的 op，三个完成函数中恰好调用一个，且只调用一次。
3. **`noexcept`**：`start` 和三个完成函数都是 `noexcept`，错误只走 `set_error`；`connect` 允许抛异常。
4. **地址稳定**：op state 从 `start` 到完成之间地址不变。
5. **完成后不再访问 `this`**：接收方可能在完成回调里销毁整个 op。
6. **签名诚实**：只调用声明过的完成；`set_error_t(std::exception_ptr)` 只在用户函数可能抛异常时出现。

`sync_wait` 和 `sync_wait_with_variant` 在 `set_error` 中共用 `detail::as_exception_ptr`：`exception_ptr` 原样传递，`error_code` 转成 `system_error`，其他错误用 `make_exception_ptr` 包装。`make_exception_ptr` 本身是 `noexcept`，但调用前构造 `system_error`（包括调用错误类别的 `message`）或复制、移动实参都可能抛出。只在转换时捕获异常，失败时返回 `std::current_exception()`。接收者保存结果后再调用一次 `loop.finish()`，由等待线程重抛。关闭异常时不编译这个转换，收到错误仍调用 `std::terminate()`。

### 停止转发与析构

`when_all` / `when_any`、`stop_when` 和需要转换 token 的 `any_sender_of` 在完成接收者之前注销转发回调。析构时，`basic_operation` 的 `inner_ops` 先于基类中的 state、`stop_when` 的 `child` 先于 `source`、擦除操作的 `inner` 先于 `stop` 销毁。因此子回调注销期间 source 仍在，但接收者可以让另一线程立即析构 op，不必等 `request_stop()` 返回。

- **回调的寿命**：锁外执行。通知线程注销正在执行的回调（包括嵌套调用的外层回调）时标记该次调用的栈变量，返回后不再碰回调；异线程注销则先解锁，再 acquire 等待 `callback_completed` 的 release。发布完成后不能靠这个回调继续访问 source。
- **source 的寿命**：停止后不再入链。锁内摘下末项时，解锁就是通知方对 source 的最后一次访问。还有后继时，`handoff` 指向通知方栈上的一次性原子标志。撤掉最后一个后继的线程在锁内先清指针，再与回调返回后的通知方争用标志。撤销方先置位，通知方 acquire 读到结果即可返回，不再访问 source；通知方先置位，才可重新加锁并清指针，栈标志在此之前一直有效。
- **交接期间的等待**：若撤销方已摘空链表却输掉交接，它带着 `kRelockingFlag` 解锁。其他注销者保留该位，只有通知方看到空链并最终解锁时才清位（release/acquire），此后才允许销毁 source。此时用户回调已经返回，不会持锁等待、等自己或等另一个用户回调。

## 数据与存储

值只存放在 op state 里；子 op 作为父 op 的成员嵌套，整条管道是一个连续对象，通常位于 `sync_wait` 的栈帧上。子接收者只是一个指向父 op 的指针：

```cpp
template <class Child, class Fn, class Rcvr>
struct then_op {
    struct child_receiver {
        using receiver_concept = receiver_t;
        then_op *op;

        template <class... Vs>
        void set_value(Vs &&...vs) && noexcept {
            op->complete(static_cast<Vs &&>(vs)...);
        }
        // 返回类型必须显式写出：推导它需要 then_op 完整，而此时 then_op 尚未定义完。
        auto get_env() const noexcept -> detail::fwd_env_t<env_of_t<Rcvr>> {
            return detail::get_fwd_env(op->rcvr);
        }
    };

    explicit then_op(Child &&child_, Fn &&fn_, Rcvr &&rcvr_)
        : rcvr(static_cast<Rcvr &&>(rcvr_)), fn(static_cast<Fn &&>(fn_)),
          child(lexec::connect(static_cast<Child &&>(child_), child_receiver{this})) {}

    void start() & noexcept { lexec::start(child); }

    template <class... Vs>
    void complete(Vs &&...vs) noexcept;

    Rcvr rcvr;
    LEXEC_NO_UNIQUE_ADDRESS Fn fn;
    connect_result_t<Child, child_receiver> child;
};
```

转发环境时，完成签名、完成域推导和运行时构造都以原始 `get_env` 表达式为准。返回左值时只借用 `const` 引用，提供者须保证环境在查询期间存活；返回纯右值时由包装器直接持有。`let_*` 在绑定到命名形参前就完成转发，避免把临时环境误判为左值。组合环境直接在 `detail::tuple` 的槽内构造；空元素也只有在可平凡复制和移动时才用空基类优化，避免在 `noexcept` 路径中复制或移动环境。

普通适配器只传递可转发的查询，重复转发不复制底层环境。`when_all` / `when_any` 的停止令牌、`let_*` 和 `continues_on` 提供的调度信息优先。

`write_env` 按 `[exec.write.env]` 先查本层写入的环境，未命中时只查接收者环境中可转发的查询。非转发属性可以直接写给 `read_env`，但在两者之间再插入一层 `write_env` 就不可见。完成签名推导和实际连接使用相同的过滤规则；未指定接收者环境时，lexec 仍可仅用写入层推导完成签名。写入层只给出启动调度器、不给出域时，接收者的 `get_domain` 不再透过，域跟随写入的调度器（cplusplus/sender-receiver#387 的第二种处理，与 `SCHED-ENV` 一致）。

`counting_scope` 令牌的 `wrap` 也会写入停止令牌。擦除 sender 需要的非转发属性应写在 `wrap` 内侧；写在外侧时即使能得到完成签名，`is_sender_to_v` 也会因缺少必需查询而返回 `false`。

`env::query` 按 `[exec.env]` 用具名的标签左值和完美转发的参数依次查找。首个可调用的表达式决定返回类型（包括引用）和 `noexcept`；未命中时通过 SFINAE 排除该重载。`fwd_env`、`env_ref` 和 `hide_sched_env` 保留所转发查询的异常约定。启用异常时，`read_env` 通过 `set_error_t(std::exception_ptr)` 报告自定义查询抛出的异常；禁用异常时不添加这条签名。调度器、停止令牌和分配器查询仍必须不抛异常。

`on` 的默认变换按 C++26 `[exec.on]` 选择返回调度器。`on(sch, sndr)` 取接收者的 `get_start_scheduler(env)`，`on(sndr, sch, closure)` 在移动前驱前查 `get_completion_scheduler<set_value_t>(get_env(sndr), env)`。缺少对应调度器时默认变换不可用，`is_sender_in_v` 为 `false`，不再回退到 `get_scheduler`。`just` 通过 `inline_attrs` 用 `get_start_scheduler(env)` 回答完成调度器查询，是前驱自己的规则。

`on` 在连接时才降级，所以它对各通道完成调度器和完成域的查询，都由它在同一环境中会降级成的 sender 回答（同 stdexec）；降级时用不复制子任务的替身代替子任务；替身像子任务一样能以常量左值连接（循环闭包每次迭代都这样重新连接子任务），能否复制、复制和移动是否抛异常也与子任务相同，复制时只复制指针。返回调度器是同线程调度器时不会切回，完成位置就是前一步的完成位置。闭包形式返回到其它调度器时，由返回调度器自己回答，不调用闭包，只能移动或只能按右值调用的闭包也能报告完成调度器；返回到同线程调度器时要经常量引用把闭包作用到替身上，这可能复制闭包持有的参数。查询是 `noexcept` 的，所以只有这样调用合法且不会抛异常时才回答完成调度器，否则不回答；完成域只在类型上计算，不受此限。为此，`on` 降级路径上构造 sender 的调用（`partial_closure`、`data_adaptor`、`continues_on`、`schedule_from`、`starts_on`、`on`、`unstoppable`）都标注了条件 `noexcept`；未标注的闭包保守地不回答。其它可转发查询交给子任务。

就地完成的 sender（`just`、`read_env`，以及 `inline_scheduler` 和 `trampoline_scheduler` 的调度 sender）在启动它的执行代理上完成，因此按 cplusplus/sender-receiver#365 以 `get_start_scheduler(env)` 报告完成调度器，而不是 `get_scheduler(env)`；用 `write_env` 只改写其中一个时两者会不同。只有 `get_scheduler` 的环境不能让这类 sender 报告完成调度器。环境自身不回答 `get_domain` 时，`get_domain(env)` 取启动调度器的完成域。按 cplusplus/sender-receiver#387，两者都有时必须是同一个域，否则 `get_domain` 编译失败；同样，属性同时回答某个完成标签的完成域和完成调度器时，完成域必须是该调度器的域。调度器的域是对它调用 `get_completion_domain<set_value_t>` 的结果：调度器自己说出的域，不说时为 `default_domain`。`hide_sched_env` 同时隐藏 `get_scheduler`、`get_start_scheduler` 和 `get_domain`，向调度器询问自身时不会递归回到环境。

调度到 `run_loop`（LWG4476）、`static_thread_pool`（与 stdexec 相同）和 `trampoline_scheduler` 不会失败：只有接收者的 stop token 可能请求停止时，调度 sender 才报告 `set_stopped_t()`，否则只有 `set_value_t()`；没有环境时它的完成签名未知，是依赖型 sender，以它为调度目标的 `continues_on` 也一样。`inline_scheduler` 只有 `set_value_t()`。`parallel_scheduler` 的后端可以报告错误，所以它的调度可能失败。

`affine(sndr)`（`[exec.affine]`）在接收者的启动调度器上完成。它连接时才降级，没有环境时是依赖型 sender（cplusplus/sender-receiver#398），降级变换与其它算法一样接收 `set_value_t` 标签（#369）。子 sender 有 `affine()` 成员时降级为该成员的结果，否则为 `continues_on(sndr, sch)`，`sch` 是启动调度器；它的调度在接收者环境中可能以停止完成时，换成 `UNSTOPPABLE-SCHEDULER(sch)`，返回途中不响应停止请求。按 #385，启动调度器隐藏 stop token 后必须只以 `set_value_t()` 完成，否则（包括没有启动调度器）不能计算完成签名，有 `affine()` 成员的子 sender 也一样。`just`、`just_error`、`just_stopped`、`read_env` 和 `inline_scheduler` 的调度 sender 的 `affine()` 返回自身；`write_env` 在子 sender 有 `affine()` 且没有写入启动调度器时，返回子 sender 的 `affine()` 写入同一环境后的 sender。降级前，`affine` 以启动调度器及其域回答成功和停止完成的完成调度器和完成域；错误完成只在子 sender 有 `affine()`、或保存子 sender 的结果不会抛异常时才这样回答，否则 `continues_on` 可能在子 sender 完成的地方报告保存失败。启动调度器是同线程调度器时都不回答，此时它在子 sender 完成的地方完成，降级后的 `continues_on` 会回答。

`task_scheduler`（`[exec.task.scheduler]`）擦除调度器的类型，构造时要求所持调度器是 `infallible-scheduler<env<>>`，即不能请求停止时只以 `set_value_t()` 完成（Mandates，编译期检查）。它的调度 sender 依环境只报告 `set_value_t()`，或再加 `set_stopped_t()`；完成调度器是这个 `task_scheduler`，域是它的 domain。相等比较看所持调度器：同类型时比较值，与其他类型的调度器比较时类型不同即不等。所持调度器连同后端不超过三个指针、对齐不超过指针且复制不抛异常时放在对象内部，否则用构造时的分配器分配一次，由副本共享；后端也保存这个分配器。它与 `parallel_scheduler` 共用同一套后端操作：每个操作就是 `receiver_proxy`，为后端预留 64 字节存储（`parallel_scheduler` 为 128 字节）。后端把 `connect(schedule(sch), WRAP-RCVR(r))` 建在这块存储里，放不下时用分配器分配；完成时先销毁它、释放存储，再完成 `r`（cplusplus/sender-receiver#392）。`WRAP-RCVR` 的环境只有 `get_stop_token`：`r` 的接收者用 `inplace_stop_token` 时就是它，否则是不会停止的 `inplace_stop_token`。调度 sender 的完成签名里没有错误，操作收到后端的 `set_error` 时调用 `std::terminate`，不能请求停止时收到 `set_stopped` 也一样（#403）。它的 domain 在任何策略下接管子 sender 在 `task_scheduler` 上完成的 `bulk_chunked` / `bulk_unchunked`（变换接收 `set_value_t` 标签，#370）。后端对所持调度器调用 `bulk_chunked(just-sndr-like, par, shape, f)` 或 `bulk_unchunked`，由那个调度器的 domain 决定怎样运行；值原样传下去（#389），函数抛出的异常成为错误（#388），`shape` 为 0 时不调用函数（#390）。

`starts_on(sch, child)` 改变的是子任务的启动位置，不保证子任务也在那里完成。它的完成属性按完成的来源推导：成功完成来自子任务，在降级后的 `let_value` 给子任务的环境中询问，其中 `sch` 是启动调度器，域也是 `sch` 的；错误和停止完成还可能来自最初的调度操作（在转发环境中询问），错误完成也可能来自移动或连接子任务时抛出的异常（位于调度成功完成处）。完成域取各来源的公共域；只有单一来源的通道才报告完成调度器，因为同类型的两个调度器可以是不同的实例。只有错误和停止通道的查询需要计算完成签名，询问成功完成调度器时不会在缺少接收者查询的环境中实例化子任务的连接。接收者的 `get_env` 返回纯右值时，子任务连接时的环境持有它的副本，否则只借用它；完成调度器查询只拿到常量引用，分不出这两种情况，所以先在借用的环境中询问子任务，子任务不回答、而接收者环境能不抛异常地复制和移动时，再在持有副本的环境中询问。`let` 和 `write_env` 的接收者总是按值返回它们拼接出的环境，所以在这样的环境中直接用副本询问；嵌套的 `starts_on` 正是在这样的环境中被询问的，每层都两种各试一次会让编译开销随嵌套层数指数增长。这只是让只在连接时那种环境中作答的子任务也能作答：子任务的回答和它会以哪些方式完成，都不应随环境借用还是持有、sender 以右值还是常量左值连接而不同，lexec 推导完成来源时不区分这些。完成域只在类型上计算，按调用 `get_completion_domain` 时环境的值类别选择借用或持有。

`let` 给第二个 sender 的 `SCHED-ENV` 与草案一致，只回答 `get_start_scheduler` 和 `get_domain`：它改变的是启动调度器，当前调度器 `get_scheduler` 仍来自接收者，`starts_on` 的子任务也一样。它的 `get_domain` 是调度器在接收者转发环境中的成功完成域，询问时隐藏该环境的调度器和域（`HIDE-SCHED`，cplusplus/sender-receiver#379），调度器什么都不说时为 `default_domain`，外层命名的域不会透到它旁边。调度器自己回答的 `get_domain`（草案现行文字的 `SCHED-ENV` 用它）不再采用：它未必是调度器完成的地方，会与 cplusplus/sender-receiver#387 的一致性要求冲突。前驱不报告该通道的完成调度器时（`let-env` 的第 2、3 种情况），第二个 sender 是在前驱完成的地方启动的，不是 `let` 操作启动的地方，所以接收者的启动调度器和域都不透给它，第 2 种情况只给出前驱的完成域；接收者的当前调度器仍然透过（cplusplus/sender-receiver#378）。`continues_on` 的调度操作同样在前驱完成处启动，其环境也不含接收者的启动调度器和域。若 `continues_on` 的目标是 `inline_scheduler` 或 `trampoline_scheduler`，调度操作在前驱完成的地方启动并就地完成，不会切回外层的启动线程。所以成功完成的调度器和域都取前驱的；前驱不说时它也不回答，不以目标调度器本身作答，否则所答调度器的域取自环境，可能与前驱报告的完成域不一致。它做事的地方同样是前驱完成处：有成功完成的域时在那里定制，前驱没有成功完成的域时，取错误和停止完成的共同域（cplusplus/sender-receiver#380 要求没有成功完成时也能找到定制）。错误和停止通道按来源推导：来源是前驱以同样方式完成；调度本身也可能这样完成时（例如有可停止的 stop token 时 trampoline 可能停止），是前驱任一方式的完成；对错误，还有保存前驱的值时可能抛出的异常。与 `starts_on` 一样，只有一个来源时才报告完成调度器，完成域取各来源的共同域；这些查询会计算前驱的完成签名。目标是其它调度器时，前驱的错误要等调度完成后才送达，调度本身也可能在未指定的执行代理上失败，所以 `continues_on` 不转发前驱关于错误完成位置的回答。

不用就不付费：

- 接收端的 stop token 是 `never_stop_token` 时，编译期跳过所有 stop callback 注册。
- 用户函数为 `noexcept` 时，不生成 try/catch，不加异常签名，下游不实例化错误路径。
- 调度器队列是侵入式的：`schedule` 的 op state 本身就是队列节点（一个 `next` 指针加一个函数指针），入队不分配。

以下操作需要分配存储：

- `spawn` / `spawn_future`：op 的生命周期脱离调用者的栈，依次选用传入环境的分配器、sender 属性的分配器、`std::allocator`。
- `task_scheduler`：所持调度器连同后端超过三个指针或复制可能抛异常时，构造时用传入的分配器分配一次，副本共享；后端预留的 64 字节放不下所持调度器的操作时，每次操作用同一个分配器分配，完成前释放。lexec 自己的调度器都放得进对象，调度操作也放得进预留存储；bulk 操作通常放不下。
- `any_sender`（含 `any_sender_of` 和 `any_scheduler` 的调度 sender）：每层擦除在 `connect` 时为真实子操作分配一次。直接查询接收者环境的 `get_allocator`，无需列入擦除查询，也不会因此向子操作公开。没有该查询时用全局 `operator new`，不查 sender 属性。

擦除虚表给出子操作的大小、对齐和原位构造、启动、析构入口。分配器须能重绑到 `std::byte`；计入对齐余量后长度溢出或超过 `max_size` 时抛 `std::bad_array_new_length`，禁异常时终止。分配时借用左值环境、原位持有值环境。先析构子操作，再用同一分配器和原始指针、长度释放；构造失败只回收已分配的块。外部资源须存活到释放，并允许在销毁操作的线程上释放。

线程池上的 `bulk` 不在此列：作业描述符就在 op state 里，见阶段 4。

### 擦除查询的借用期限

`any_sender<AnyReceiver, SenderQueries>` 构造时检查具体 sender 的属性查询 `SenderQueries`，`connect` 时才检查 `AnyReceiver` 列出的查询能否由具体接收者回答。不满足要求的重载不参与匹配，可分别用 `std::is_constructible_v` 和 `lexec::is_sender_to_v` 检查。

探测擦除候选时先匹配完成签名，签名匹配后才检查实际连接。框架在确定 sender 的值类别后检查子连接，避免因缺少子操作所需的查询而阻断其他候选（例如 `std::variant` 的另一个选项），也不为未选中的 `const &` 重载重复展开整条管道。

两侧都看原对象的 `get_env()` 返回类型，不看擦除后按值返回的代理。以 `const` 左值调用 `Q{}(env)`；显式转发接收者的 `get_allocator` 时，复用连接时保留的环境，以免嵌套操作从临时资源分配。其他查询仍每次重新取得环境。查询及其结果到声明类型的隐式转换（包括复制）都必须不抛异常。小型且构造不抛异常的调度器可以按值转换成 `any_scheduler`。按值返回的视图、指针或 `reference_wrapper` 不拥有目标，仍须由提供者保证目标存活。

声明 `T const &` 或 `T &` 时，`get_env()` 必须返回稳定左值，`Q{}(env)` 也必须返回能直接绑定的左值。允许增加 `const` 或绑定到可访问的基类子对象；不接受值转引用、`short const &` 转 `int const &`、用户定义转换或右值引用。即使临时视图实际指向长期存活的对象，也保守拒绝。类型检查不能证明用户返回的引用有效；提供者仍须保证环境和所借对象活到最后一次使用，不能假定移动或消费 sender 后借用仍有效。

例如 `get_env()` 按值返回 `prop{Q{}, value}` 时，临时环境在 vtable 查询函数返回时就已销毁，`prop::query` 返回的成员引用不能传出。`write_env` 生成的组合环境也是值。迁移有两种方式：

- 只需要值时，改用 `queries<T(Q) noexcept>`；若直接擦除 `read_env(Q{})`，相应地把完成签名改为 `set_value_t(T)`。
- 需要保留对象身份时，把环境存为接收者或 sender 的成员，改为 `Env const &get_env() const noexcept { return env; }`，并让 `Q` 直接返回稳定对象的左值引用。

`any_scheduler<AnySender, SchedulerQueries>` 只为 `SchedulerQueries` 列出的 `R(Q) noexcept` 增加静态虚表入口，不增加每个对象的存储或分配。构造时分别检查 `AnySender` 能否容纳 `schedule(sch)`、`Q{}(sch)` 是否满足上述规则。查询时直接用所持调度器的 `const` 左值调用 `Q`，不经过 `get_env()`。不能假定借用其成员的引用在调度器移动、赋值或销毁后仍有效。

例如显式列出 `forward_progress_guarantee(get_forward_progress_guarantee_t) noexcept` 时，`run_loop` 调度器保留 `parallel`，`inline_scheduler` 则由查询对象回退到 `weakly_parallel`。此查询须声明返回该枚举值，避免在 `noexcept` 的公开查询中再从代理类型转换。未列出时（包括默认空列表），查询对象在擦除层就回退到 `weakly_parallel`。`schedule()` 的 sender 属性仍由 `AnySender` 的属性列表和完成调度器提供，不会附带 `SchedulerQueries`。

## 放弃的方案

- **`tag_invoke` 定制**：C++26 已改为成员函数（P2855）。`tag_invoke` 依赖 ADL 大重载集，在没有 concepts 的 C++17 下编译更慢、报错更难读，也会让迁移到 std 变难。
- **future/promise 风格**：每个 continuation 都需要堆上共享状态加同步。
- **默认类型擦除**：阻断内联，只在 ABI 边界作为可选工具。
- **内部使用 `std::tuple` / `std::variant`**：`std::variant` 有 valueless 状态且对不可移动类型不友好；libstdc++ 的 `std::tuple` 是递归继承实现，编译慢且不是聚合体。内部用精简实现，只在标准规定的用户可见位置（`sync_wait` / `sync_wait_with_variant` 的返回值、`into_variant`）使用 std 类型。

## 与 stdexec 的关系

- **借鉴**：成员函数定制点、`__sexpr` 式的钩子描述、completion signatures 变换工具、`inplace_stop_token` 的实现、侵入式 `run_loop`。
- **规避**：编译时间问题。从阶段 1 起记录编译耗时，数据见 `docs/baselines.md`。手段包括：
  - 用 `static_cast<T&&>` 代替 `std::forward`；
  - 基于别名的元函数；
  - 编译器内建（`__type_pack_element`、`__make_integer_seq`）；
  - 减少 SFINAE 层数。

与标准的已知差异：

- `sync_wait` / `sync_wait_with_variant` 位于 `lexec::`，标准中在 `std::this_thread::`。
- `sync_wait_with_variant` 把值直接构造进结果的 variant，每个值只移动一次；标准写成先 `into_variant` 再 `sync_wait`，再把 variant 移出来，要多移动两次整个 variant。返回类型、停止与错误的处理与标准相同。
- `then` / `upon_error` / `upon_stopped` 直接调用函数对象，暂不支持成员指针；标准使用 `std::invoke`。
- 没有域或标签定制时，`connect` 直接连接原 sender；标准的 `default_domain` 会先把右值 sender 移动成一个新值（LWG4368），这里为零拷贝省掉这次移动。公开的 `transform_sender` 仍对右值返回新值，对左值返回原引用。
- `let_*` 和 `when_all` 按完成标签分别报告完成 domain，但不检查该标签的完成是否真会发生；`when_all` 的成功完成取各子 sender 成功完成的公共 domain，错误和停止取各子 sender 所有完成方式的公共 domain。没有信息时报告 `default_domain`；标准在没有该标签的完成时不可查询。
- `default_domain::apply_sender`，以及 `sync_wait` / `sync_wait_with_variant` 按 domain 分派，尚未实现。
- 计数作用域的 `join()`：接收者环境没有 `get_start_scheduler` 时，在结束最后一个关联的线程上直接完成；标准此时不能连接。
- `spawn_future`：交付遵循 C++26 工作草案 `[exec.spawn.future]` §9–14。只有消费和转发 `request_stop()` 返回后的停止尝试都先于任务完成，消费者才提前收到 `set_stopped`；否则交付任务的实际结果（值、错误或任务自身的停止）。提前结束消费时，这里仍保留共享状态和作用域关联，直到任务实际完成。
- `inplace_stop_source::request_stop` 允许正在执行的回调销毁这个 source（连同还没执行的回调），之后不再访问它；co2 的 `stop_source` 也有这一保证，标准没有写。`when_all`、`when_any`、`stop-when`、`any_sender_of` 都按标准的写法把接收者的停止请求转发给操作自己的 source，子操作若在这次请求里同步完成，接收者可以立即销毁整个操作，source 也随之销毁。stdexec 在 `when_all` / `when_any` 里改为转发期间多占一个计数；照此实现时 TSan 发现，这次加一若落在计数归零之后，操作会完成两次，所以这里在 source 一侧解决，转发方只调用 `request_stop`。
- `affine` 降级前以启动调度器及其域回答完成调度器和完成域（错误完成的条件见上文）；草案的默认属性转发子 sender 的回答，那不是 `affine` 完成的地方。需要 `UNSTOPPABLE-SCHEDULER` 时，降级后的 sender 按草案以这个包装作完成调度器，类型与降级前的回答不同，域相同。
- `task_scheduler` 的后端用所持调度器的 `bulk_chunked` / `bulk_unchunked` 运行 bulk 作业，分块由那个调度器决定；草案写成 `bulk(just-sndr-like, par, num_chunks, fn)`，由后端选定等长的块。
- `as_awaitable` 的 awaiter 经 co2 的完成通道报告错误（`co2::Error`），不在 `await_resume` 里重新抛出 `exception_ptr`；promise 有 `return_stopped()` 时停止也经这条通道，只有 `unhandled_stopped()` 的 promise 才按草案处理停止。被等待的左值 sender 先复制一份，草案直接连接这个左值。
- `coro::as_sender(awaitable)` 按 awaitable 本身等待，不经过 promise 的 `await_transform`（草案的 with-await-transform），所以完成签名与接收者无关。
- `task` 的协程体接不住它等待的操作的错误：co2 的挂起点不能写在 `try` 里。错误直接结束 task：能转换成 `error_types` 中唯一一项时以那个类型完成，否则在开启异常且 `error_types` 含 `exception_ptr` 时按 AS-EXCEPT-PTR 完成，两者都不行时编译失败。草案里错误作为异常在 `co_await` 处抛出，逃出协程体后按 `exception_ptr` 完成或 `terminate()`；默认的 `error_types` 下两者的完成相同。
- `task` 的帧用 co2 的 `CO2_BEG_WITH_ALLOCATOR(task<T>, alloc, (params), ...)` 指定分配器，代替草案协程参数里的 `allocator_arg, alloc`；不指定时用 `std::allocator`，草案用 `allocator_type()`。关闭异常时 `error_types` 默认为空，草案是 `completion_signatures<set_error_t(exception_ptr)>`。`Environment::await_storage_size` 是 lexec 的扩展，指定帧内为 awaiter 留的字节数。
- `task` 有 stdexec 的 `as_awaitable(p)` 和 `affine()` 成员（草案没有，对应 cplusplus/sender-receiver#407）：在 task 里等待 task 时以对称转移启动，`task<T&>` 给出引用。不在 `inline_scheduler` 上的 task 把 co2 awaitable 当作 `coro::as_sender` 得到的 sender、经 `affine` 等待，这要求开启异常；这样等待返回引用的 awaitable 时得到副本（#407 尚未解决）。
- `parallel_scheduler` 的后端接口以 `lexec::span<std::byte>` 代替 `std::span<std::byte>`：后端是编译进运行时的虚函数，其签名不能随语言模式改变。`receiver_proxy::try_query` 只在接收者的 stop token 本身是 `inplace_stop_token` 时返回它，其余情况返回 `nullopt`（标准允许由实现决定）。关闭异常时，完成签名里没有 `exception_ptr`，后端若报告错误则调用 `std::terminate`。
- 线程池上的 `bulk` 系列把前驱的值移动存入 op state，向下游发送的是这些衰变后的值（标准允许「值或其衰变副本」）；它的 `bulk_unchunked` 每次领取一批下标，仍逐个下标调用函数，但不保证每个下标各在一个执行代理上（标准对此只是推荐做法）。

## 协程桥

`lexec/coro/co2.hpp` 把 lexec 与 [co2](https://github.com/lvyues1994/coro) 接起来，不在 `execution.hpp` 里。桥需要支持三种完成通道的 co2 头文件，且仍需开启异常；lexec 核心库不依赖 co2。命名空间是 `lexec::coro`。

- **协程 task**：`lexec::task<T, Environment>`（`[exec.task]`）在 `lexec/coro/task.hpp` 里，需要 co2，不需要异常。协程写成 `auto f(int x) CO2_BEG(lexec::task<int>, (x), locals...) { ... CO2_RETURN(v); } CO2_END`。
  - 惰性：`connect` 得到的操作在 `start` 时才恢复协程。task 的调度器 `start_scheduler_type` 默认是 `task_scheduler`，由连接处环境的启动调度器做成；不是由它做成的调度器（类型不同，或由分配器、默认构造做成）先调度过去再运行协程体（cplusplus/sender-receiver#386）。
  - 每次 `co_await` 都经过 `affine`，之后协程体回到 task 的调度器；`start_scheduler_type` 为 `inline_scheduler` 时不经过。promise 的环境给出调度器、`allocator_type` 的分配器、task 的 stop token，以及 `Environment` 的可转发查询。
  - stop token 与接收者的类型相同时直接共用；接收者不能停止、task 的 token 是 `inplace_stop_token` 时给一个不能停止的 token（LWG 4663）；否则建 `stop_source_type`，在 `start` 时注册转发回调，完成前注销（#376）。
  - 错误与停止：被等待的操作出错或停止时 task 随之结束，规则见「与标准的已知差异」。`CO2_YIELD(lexec::with_error{e})` 以 `e` 完成。协程体抛出的异常按草案处理。完成前先销毁协程帧，再通知接收者，帧只销毁一次（#375）；`error_types` 没有 `exception_ptr` 时不提及 `set_error(exception_ptr)`（#404）。
  - 等待 task：`as_awaitable(p)` 以对称转移启动子 task，子 task 的调度器由父 task 的启动调度器做成，完成后直接恢复父 task；`affine()` 只在子 task 不在父 task 的调度器上完成时才调度回去。同步完成的长链不会加深栈。
  - 等待 co2 awaitable：不在 `inline_scheduler` 上时经 `affine(coro::as_sender(awaitable))` 等待；在 `inline_scheduler` 上时直接按 co2 协议等待，promise 的 `get_stop_token()` 第一次被询问时才建一个 `co2::stop_source`，转发 task 的停止请求。
  - awaiter 放在帧内的槽里：promise 以 `await_storage_size`（默认 384 字节，`Environment::await_storage_size` 可改）告诉 co2 槽的大小。等待 `schedule`、`then`、`let_value` 和 task 都放得下，`when_all` 两个子 sender 时约 416 字节，需要更大的槽。

- **在 promise 的环境中等待 sender**：`lexec::as_awaitable(expr, p)`（`[exec.as.awaitable]`）和 `lexec::with_awaitable_senders<P>`（`[exec.with.awaitable.senders]`），在 `lexec/coro/as_awaitable.hpp` 和 `with_awaitable_senders.hpp` 里，需要 co2，不需要异常。
  - `as_awaitable` 按草案的顺序选择：`expr.as_awaitable(p)`；经 `transform_sender` 和 `get_await_completion_adaptor` 准备好的 sender 的 `as_awaitable(p)`；本身就是 awaiter 的 `expr`；该 sender 的 awaiter；否则 `expr` 本身。桥为 lexec sender 提供的 ADL awaiter 不算作现成的 awaiter，这类 sender 照样在 promise 的环境中等待。
  - 被等待 sender 的接收者带有 promise 环境中可转发的查询。该环境没有 stop token、而 promise 有 co2 的 `get_stop_token()` 时，再加上 co2 的 stop token。
  - 值是 `co_await` 的结果：唯一的值、`void`，或多个值组成的 `std::tuple`。错误经 co2 的错误通道以 `co2::Error` 结束协程：错误码原样传递（`co2::Error` 不装值为零的错误码，开启异常时它按 AS-EXCEPT-PTR 转成 `system_error`），其余错误在开启异常时转成 `exception_ptr`；关闭异常时只接受能转成错误码的错误，否则编译失败。
  - promise 有 `return_stopped()` 时，`set_stopped` 经它结束协程。为标准写的 promise 只有 `unhandled_stopped()`，这时按草案处理：不再恢复协程，恢复 `unhandled_stopped()` 返回的句柄。sender 可能停止、promise 两者都没有时编译失败。
  - `with_awaitable_senders` 提供草案的 `await_transform`、`set_continuation`、`continuation` 和 `unhandled_stopped`，句柄都是 co2 的。
  - awaiter 与桥相同：在 `await_suspend` 之前只持有 sender，在 `start` 里同步完成时不挂起。只有 sender 可能出错、或保存值可能抛异常时才为 `co2::Error` 留存储，等待线程池上的 `schedule` 仍放得进 co2 的内联槽。
- **在 co2 协程里等待 sender**：lexec 的 sender 可以直接 `CO2_AWAIT(sndr)` 或 `CO2_AWAIT_SET(value, sndr)`。`any_sender_of<set_value_t(int)>` 和 `coro::task_sender<T>` 只能移动，具名对象要用 `std::move`。擦除类型仍需单独包含 `lexec/any_sender_of.hpp`，与桥的包含顺序无关。至多支持一种成功签名，结果是一个值、`void` 或多个值的 `std::tuple`。co2 先调用 `await_completion()`，只有成功才由 `await_resume()` 取值。
  - C++17 下，经过 promise 的 `await_transform` 后，co2 的 `toAwaiter` 先找成员 `operator_co_await`，再经 ADL 找非成员，最后用对象本身作 awaiter。ADL 不逐层搜索父命名空间，但会考虑模板实参。因此 `lexec`（擦除）、`lexec::detail`（算法等）、`lexec::coro`（`task_sender`）和 `lexec::coro::detail`（`schedule_sender`）通过 `using` 共享同一个函数，关联多个命名空间时也只有一个桥接候选。
  - 桥只按最外层类型匹配库内 sender，再转发给 `coro::as_awaitable`。新 sender 类型需在桥的 `enable_co2_adl_v` 中登记。第三方 sender 即使以 lexec 类型为模板实参，也保留自己的等待定制；显式 `coro::as_awaitable(sndr)` 则按 sender 协议等待。
  - `read_env(get_scheduler)` 在等待环境中取不到调度器，无法求出完成签名；`when_any(just(1), just(2.5))` 能求出完成签名，但有两种成功签名。桥在构造 awaiter 时才分别报错，co2 的 `AwaiterOf` 查型和 `noexcept` 探测不触发这两项诊断。
  - 直接等待与显式适配使用同一个 awaiter，不增加包装或分配。co2 把 awaiter 移进帧里的槽，所以 awaiter 在 `await_suspend` 之前只存 sender，到了最终地址才在同一块存储里 connect，op state 由此不必可移动。代价是 sender 在 connect 之前多移动一次。`static_thread_pool` 的调度操作在 64 位 Linux 上放得进默认的 64 字节内联槽；超过槽容量的 awaiter 和擦除 sender 的 connect 仍各有自己的分配。
  - 在 `start` 里、在同一线程上同步完成的 sender 不挂起协程，同步 sender 的循环不会加深栈；其他完成都在完成处恢复协程，即使 `start` 还没返回（co2 在调用 `await_suspend` 之前就把协程视为挂起），因此 `schedule` 之后协程一定在调度器的线程上继续。
  - `set_error` 与 `sync_wait` 共用 `lexec::detail::as_exception_ptr`，在错误引用仍有效时完成转换：`exception_ptr` 原样传递，`error_code` 变成 `system_error`，其余包装成异常。若转换失败则保存转换异常。`await_completion()` 把异常交给 `co2::Error`，最终由 `co2::syncWait` 重抛或 `coro::as_sender` 转交。
  - 被等待的 sender 看到的环境只有 stop token。桥用 `co2::detail::stopTokenOf` 从等待者的句柄取 `co2::stop_token`，包成 lexec 的可停止 token `coro::stop_token`，其回调就是 co2 的侵入式 `stop_callback`，不分配。
  - `co2::unstoppable(sndr)` 传入类型擦除的 `co2::coroutine_handle<>`，sender 看到空 token（`stop_possible()` 为假）。这只屏蔽外层的停止请求，sender 自己的 `set_stopped` 和 `set_error` 仍通过 `await_completion()` 传给协程。
- **co2 的 `Task` 当作 sender**：`coro::as_sender(task)`。Task 最终转移到 op state 内嵌的手写 co2 帧，不另分配续体。其他 co2 awaitable 也可以 `coro::as_sender(awaitable)`：操作从一个手写的、带类型 promise 的 co2 帧等待它，promise 担任 `[exec.connect]` 的 connect-awaitable-promise，`get_env()` 给出接收者环境中可转发的查询，`get_stop_token()` 把接收者的停止请求交给 co2，`unhandled_stopped()` 以 `set_stopped` 完成接收者。完成签名与草案相同：`await_resume` 的结果、`set_error_t(exception_ptr)` 和 `set_stopped_t()`。
  - `connect` 不建停止源。`start` 时，接收者的 `coro::stop_token` 直接传给 Task。对其他 token，静态不可停止或 `stop_possible()` 为假时传空 token；否则构造 co2 `stop_source`（分配一次）并注册转发回调，已请求的停止也会在 Task 启动前传入。
  - `start` 只捕获准备停止桥时的异常。若分配或注册失败，按构造的逆序清理（先回调，后停止源），只销毁已构造的对象并清除存活标记，再发送一次 `set_error(std::exception_ptr)`，立即返回。Task 仍停在初始挂起点，随操作析构回收。
  - 准备成功后才在捕获范围外调用 `TaskAccess::start`，它可能同步转移到手写帧。完成时先注销回调。`TaskAccess::completionOf` 会取走错误或停止；只有成功才调用 `takeResult`。任何完成通知都可能立即销毁操作，发送后不再访问它。
  - Task 的原生 `error_code` 由 `lexec::detail::as_exception_ptr` 转成 `system_error`，转换失败时则保留转换异常。两者都走 `set_error(std::exception_ptr)`，即使 `error_category::message()` 抛出 `coro::stopped_error` 也不例外。
- **co2 的 `Scheduler` 当作 lexec 调度器**：`coro::scheduler{pool}`，排队的是嵌在操作里的帧，不分配。与 `run_loop` 一样，只有可能请求停止时才报告 `set_stopped`，所以可以放进 `task_scheduler`，作为 task 的启动调度器。
- **停止与迁移**：等待到 `set_stopped` 时，Task 通过 `return_stopped()` 停止，不再抛 `coro::stopped_error`。反向适配时，只有原生停止和 Task 已持有的旧式 `coro::stopped_error` 异常才映射成 `set_stopped`。`co2::scheduleOn` 在目标线程恢复时也是取消点。自定义 promise 要能接收 `return_stopped()`，手写包装 awaiter 应转发 `await_completion()`。
  - `co2::syncWait(task)` 现在返回 `co2::optional<T>`（`void` 对应 `co2::optional<co2::Unit>`），空表示停止。对 `Task<bool>`，先检查 `result.has_value()`，再读 `*result`；直接判断 `result` 测的是有没有值。要在协程里区分三种结果，可用 `co2::asResult`。
- **与 co2 的耦合**：手写帧依赖 `co2::detail::FrameHeader` 的布局和 `FrameState::suspended`。开发构建在 [tests/CMakeLists.txt](../tests/CMakeLists.txt) 中固定 [co2 `03b713d`](https://github.com/lvyues1994/coro/commit/03b713db34d22c1d38e20530e933c400cfc2efbc)。自行提供头文件或设置 `FETCHCONTENT_SOURCE_DIR_CO2` 时，也要使用包含[停止回调登记修复](https://github.com/lvyues1994/coro/pull/2)的兼容版本；Clang 12 还需要[挂起点兼容修复](https://github.com/lvyues1994/coro/pull/3)；`task` 还需要 promise 指定 awaiter 槽容量的 [`await_storage_size`](https://github.com/lvyues1994/coro/pull/4)，旧版本会忽略它。更新后请重新编译使用桥的代码。
  - **跨线程停止**：旧版 `fe59e19` 在登记回调解锁后才写入 `registered`，可能与另一线程在回调中同步完成并销毁操作时的读取竞争。修复后，`stop_callback` 先置位再登记，登记成功后不再访问该节点。
- **与 C++26 的差异**：co2 用 `await_completion()` 和 `return_stopped()`，不是 `unhandled_stopped()`；awaiter 超出 co2 的内联槽（例如 MSVC 上 `exception_ptr` 为两个指针宽）时，co2 会为它分配一次。

## 命名与风格

统一使用标准库风格的 snake_case。其余规则：用 `struct` 关键字、east const、不写裸 `new`、严格的 `noexcept` 纪律。抽象接口只出现在冷路径（线程池后端、`parallel_scheduler` 后端）。

## 工程结构

```
lexec/
  CMakeLists.txt  CMakePresets.json
  cmake/         仅用于自身开发构建的选项
  include/lexec/
    execution.hpp  execution_policy.hpp  stop_token.hpp  any_sender_of.hpp（类型擦除，需单独包含）
    detail/      config.hpp meta.hpp tuple.hpp spin_wait.hpp manual_variant.hpp exception_ptr.hpp
    core/        completion_tags.hpp completion_signatures.hpp env.hpp queries.hpp domain.hpp
                 transform_sender.hpp receiver.hpp operation_state.hpp sender.hpp
                 sender_traits.hpp scheduler.hpp
    framework/   basic_sender.hpp sender_adaptor_closure.hpp
    algorithms/  just.hpp then.hpp let.hpp read_env.hpp write_env.hpp into_variant.hpp
                 stopped_as.hpp sync_wait.hpp when_all.hpp continues_on.hpp starts_on.hpp bulk.hpp
                 associate.hpp spawn.hpp（spawn / spawn_future） stop_when.hpp
                 repeat.hpp（repeat_until / repeat / repeat_n） affine.hpp ...
    scopes/      counting_scope.hpp（scope 概念、simple_counting_scope、counting_scope）
    schedulers/  run_loop.hpp inline_scheduler.hpp static_thread_pool.hpp parallel_scheduler.hpp
                 trampoline_scheduler.hpp task_scheduler.hpp
    coro/        co2.hpp（与 co2 协程库的桥，可选）
  src/           static_thread_pool.cpp parallel_scheduler.cpp（默认后端） bwos_queue.hpp（运行时库的私有实现）
  tests/         按层组织，含 static_assert 编译期测试、头文件自包含检查和 -O2 汇编比对；
                 replacement/ 为替换 parallel_scheduler 后端的独立测试程序；coro/ 为协程桥的测试程序
                 （拉取 co2）
  bench/         编译时间探针；pool/ 与 bulk/ 下为与 stdexec 对比的线程池和数据并行基准（stdexec 版以 C++20 编译），bulk/ 另含手写线程组作参照
  examples/
```

- `lexec::lexec`：只含头文件的核心（INTERFACE 目标），除标准库外没有依赖；标准库以 TBB 实现 `<execution>` 时链接 `TBB::tbb`（见「执行策略」）。
- `lexec::runtime`：线程池等需要编译的运行时（STATIC 目标），阶段 3 引入。
- Presets：GCC 和 Clang 各有 debug、release、asan（含 ubsan）、tsan、noexcept 五种。
- 开发构建通过 `prlimit` 给每个编译器进程设 4 GiB 地址空间上限（`LEXEC_COMPILE_MEMORY_LIMIT`），模板实例化失控时编译报错退出，而不是耗尽机器内存。
- 测试以 `-std=c++17` 构建，警告全开并使用 `-Werror`；CI 另外以 C++20 / C++23 构建，并在 GCC 10 / Clang 12 上验证最低版本。

## 实施计划

**阶段 0：工程骨架**

- 内容：CMake 目标、presets、doctest、编译矩阵、CI。
- 验收：所有 preset 下构建和测试通过。

**阶段 1：协议地基与框架**

- 内容：
  - 第 1–3 层的全部内容；
  - `basic_sender` 框架；
  - 基于框架实现 `just` / `just_error` / `just_stopped`、`then` / `upon_error` / `upon_stopped`、`run_loop`、`sync_wait`。
- 验收：
  - completion signatures 的编译期测试；
  - 拷贝/移动计数测试，证明 `just(x) | then(f) | then(g)` 满足零拷贝定义；
  - 统计全局 `operator new` 调用次数，证明零分配；
  - stop token 并发注销的压力测试在 TSan 下通过；
  - 测试中保留一个手写的 `then` 作为参照：框架版 op state 的 `sizeof` 与之相同，`-O2` 下生成的汇编也相同；
  - 建立编译时间基线。

**阶段 2：单线程算法与定制**

- 内容：
  - `let_value` / `let_error` / `let_stopped`：前驱与第二个操作共用 `detail::manual_variant` 存储，前驱的操作在调用函数之前销毁（P3373）；
  - `read_env`、`write_env`、`unstoppable`、`into_variant`；
  - `stopped_as_optional` / `stopped_as_error`：与标准相同，由 `transform_sender` 降级为 `let_stopped`、`then`、`just` 的组合；
  - 按 C++26 最终版（P3826）实现的 domain：`default_domain`、`get_domain`、`get_completion_domain<Tag>`、带环境参数的 `get_completion_scheduler`、`transform_sender(sndr, env)`；`connect` 和带环境的签名计算都作用于变换后的 sender。
- 验收：每个算法的值、错误、停止三个通道测试；noexcept 传播测试；只能移动的类型的测试；自定义 domain 的值变换、启动变换和多步变换测试；编译时间与阶段 1 对比。

**阶段 3：并发**

- 内容：
  - `when_all` / `when_all_with_variant`，自带 `inplace_stop_source`，任一子任务出错或被取消时取消其余兄弟任务；
  - `schedule` / `starts_on` / `continues_on` / `on` / `schedule_from`；
  - `static_thread_pool`（编译进 `lexec::runtime`）：每个 worker 一个 BWoS 本地队列（32 块 × 8 槽，属主当前块不可被窃取，所以块要小）和一个只由属主取的无锁远程栈；worker 内部的提交进本地队列，外部提交按线程局部计数轮转到各 worker 的远程栈；worker 用「运行 / 休眠 / 已通知」三态加互斥锁休眠，提交方只在目标休眠时才进入系统调用；空闲时先以 pause 自旋轮询，再休眠。数据见 `docs/baselines.md`；
  - MSVC 支持（未验证，见上）；
  - 不含 `split`：它已被 P3682 从 C++26 移除，分叉执行由阶段 5 的 `spawn_future` 覆盖。
- 验收：TSan 全部通过；取消竞态压力测试；与 stdexec 的 `static_thread_pool` 对比调度往返延迟（p50 / p99）和多提交线程下的吞吐。

**阶段 4：数据并行**

- 内容：
  - `bulk` / `bulk_chunked` / `bulk_unchunked`：与标准相同，`bulk` 由 `transform_sender` 降级为 `bulk_chunked`，所以定制 `bulk_chunked` 的 domain 也定制了 `bulk`；默认实现在前驱完成的执行代理上运行，`bulk_chunked` 以整个区间调用一次函数，`bulk_unchunked` 逐个下标调用；
  - 线程池通过 domain 定制 `bulk_chunked` / `bulk_unchunked`，不分配：op state 里只有一个作业描述符，发布到线程池的作业链表；作业切成 min(元素数, 4×worker 数) 块，worker 取任务前先加入还有分块可领的作业，以原子计数领取分块，发布作业的线程自己也立即参与；作业以引用计数管理，最后离开的线程通知下游，这也保证作业的内存在无人访问之后才可能被释放；前驱的值跨线程时移动一次存入 op state；自旋中的 worker 每轮只从 2 个对象窃取，以便尽快看到新作业；
  - `parallel_scheduler` 与 `get_parallel_scheduler()`，以及 `get_forward_progress_guarantee`：
    - 后端接口 `parallel_scheduler_replacement::parallel_scheduler_backend` 与标准相同；每个操作自身就是 `receiver_proxy` / `bulk_item_receiver_proxy`，并为后端预留 128 字节存储；
    - 它的 domain 在任何策略下接管 `bulk_chunked` / `bulk_unchunked`：并行策略按 `shape` 调用后端，其余策略以一次调用跑完全部下标；
    - `lexec::runtime` 的默认后端是一个每硬件线程一个 worker 的 `static_thread_pool`，在预留存储里建立任务和 bulk 作业，不分配；它单独在一个源文件里，程序自己定义 `query_parallel_scheduler_backend` 时，静态库的这个成员就不会被链接（GCC / Clang 上它另外是弱符号）。
- 验收：从 1 到 N 线程的扩展性曲线，与手写 `std::thread` 常驻线程加屏障分块以及 stdexec 对比；分块粒度由基准决定。

**阶段 5：结构化并发与边界工具**

- 内容：
  - `simple_counting_scope` / `counting_scope`、`spawn` / `spawn_future` / `associate`，按 C++26 最终草案（`scope_association` / `scope_token`）实现：
    - 作用域把状态与计数放在一个原子字里。正在 join 时，最后一次解除关联先取登记 join 的锁，再用 CAS 核对状态和计数、同时提交归零与 joined，并在锁内摘下所有等待者。解锁后只遍历局部链表，不再访问作用域：另一个 join 此时就可以完成并销毁它。其他解除关联仍不取锁；
    - `join()` 异步完成时经接收者的 `get_start_scheduler` 调度；为此新增该查询，`sync_wait` 的环境与 SCHED-ENV 都回答它；
    - `counting_scope` 的 token 以 `stop-when` 包装 sender，实现为操作里的一个 `inplace_stop_source`，作用域的 token 与接收者的 token 都向它请求停止；
    - `associate` 的关联在 `connect` 时转交给操作，操作销毁后才解除。移动 `associate` 的返回值时，若内部 sender 的移动构造抛出异常，原对象仍负责先析构内部 sender、再解除关联，不保证载荷的值不变；
    - `spawn` / `spawn_future` 用环境、sender 环境或 `std::allocator` 中的分配器分配状态，释放内存之后才解除关联。`spawn_future` 用同一组原子标志决定投递和回收。通常由消费与完成的后到者投递结果并回收。若已有一方负责投递，停止回调直接返回；否则「取消中」位保住状态，转发停止期间的完成和消费只发布结果和接收者。转发返回时，若消费者已登记，取消方接手：有结果（包括本次请求同步产生的值或错误）就投递后回收，否则只投递停止，留给任务完成方回收。若尚未登记，消费时先查结果再查停止。未消费就放弃时只请求停止，由放弃与完成的后到者回收；
  - `any_sender_of`（`lexec/any_sender_of.hpp`，不在 `execution.hpp` 里），形状与 stdexec 的新接口相同：`any_receiver<Sigs, queries<R(Q) noexcept...>>` 描述擦除后的接收者，`any_sender<AnyReceiver, SenderQueries>` 是擦除后的 sender，`any_scheduler<AnySender, SchedulerQueries>` 是擦除后的调度器，`any_sender_of<Sigs...>` 是只有完成签名的简写：
    - `any_sender` 不可复制，移动不抛异常。转换构造先排除自身类型，再判断源类型是否为 sender，最后依次检查它在擦除环境中的实际完成签名是否都已声明、属性是否满足[擦除查询的借用期限](#擦除查询的借用期限)。这样首次 `connect` 时，domain 查询移动构造的 `noexcept` 就不会递归触发同一查询；
    - 擦除后的接收者是一个指针加一张静态 vtable，环境只回答列出的查询和 `get_stop_token`（`inplace_stop_token`）；接收者的 token 是 `inplace_stop_token` 时直接传递，不可停止时给空 token，否则由操作里的 stop source 转发；
    - 构造时，不超过 4 个指针、对齐不超过 `std::max_align_t` 且移动不抛异常的 sender 内联存放，否则用 `new`；此时还没有接收者环境；
    - `any_scheduler` 同样内联存放调度器，`schedule()` 的 sender 在属性里报告这个 `any_scheduler` 为完成调度器；两个 `any_scheduler` 相等，当且仅当所持调度器类型相同且相等；
  - `when_any`，语义与 stdexec 相同：第一个完成的子 sender 胜出，不论哪个通道；它的结果衰变后存入 op state，其余子 sender 被请求停止，全部结束后才把结果交给接收者，接收者此时已请求停止则改为 set_stopped。完成签名是各子 sender 签名衰变后的并集加上 set_stopped，存储结果可能抛异常时再加 `set_error_t(std::exception_ptr)`；环境与 stop source 的转发和 `when_all` 共用；
  - `sync_wait_with_variant`：阶段 1 漏掉了，这时补上，与 `sync_wait` 共用等待和存储结果的实现；
  - 循环类算法 `repeat_until` / `repeat` / `repeat_n` 与 `trampoline_scheduler`，名称和语义取自 stdexec（`exec::repeat_until` 等）：
    - 每一轮以左值重新 connect 子 sender，上一轮的 op state 在它自己的完成里被替换；`repeat_until` 的子 sender 以一个可转换为 `bool` 的值完成，`true` 结束循环，`std::false_type` 永不结束；`repeat` 只因错误或停止结束；`repeat_n` 为 0 时不启动子 sender 直接完成；
    - 每一轮都经过 trampoline 开始：同一线程上嵌套超过 16 层或栈增长超过 4096 字节时，这一轮排进最外层那次运行的队列，等栈退回去再执行，所以同步完成的循环不会撑爆栈；开始之前检查接收者的 stop token，已请求停止则以 set_stopped 结束；
    - trampoline 的队列是侵入式的，循环状态本身就是队列节点，不分配；`thread_local` 只有一个指向最外层运行的指针；
    - `sync_wait` 和 `sync_wait_with_variant` 在 `connect` 前暂时清空这个线程局部指针，让启动和驱动 `run_loop` 期间的循环独立运行，不必等外层回调返回。退出时（包括异常退出）由 RAII 恢复原帧，不执行或重排外层队列；
    - 与 stdexec 的不同：结束时不先销毁子 op、也不复制错误，错误按引用原样转发，子 op 随循环 op 一起销毁，所以复制错误不会带来 `exception_ptr`；每一轮不另外 connect 一个 trampoline 的 schedule sender（stdexec 用 `sequence(schedule(trampoline), child)`），循环状态直接挂到 trampoline 上；stdexec 的 trampoline 在最外层那次运行里没有记录栈的起点，第一层嵌套总会被排队，这里从最外层开始计量；
    - 循环不报告完成调度器；完成 domain 是可能发出该完成的各处的公共 domain：值完成来自子 sender 的值完成（`repeat_n` 另有计数为 0 时的启动处），错误来自子 sender 的错误和值完成（重新 connect 的异常在后者里发出），停止来自子 sender 的停止、值完成和启动处。

  在此之前先完成了与 co2 协程库的桥，见「协程桥」。

**阶段 6：协程（基于 co2）**

- lexec 不使用 C++20 协程，`[exec.coro.util]` 的功能用 co2 的协程核心实现：帧、句柄、`CO2_*` 宏和含完成通道的等待协议。
- 内容：
  - C0（核心库，不依赖 co2）：`affine` 与 `task_scheduler`；`run_loop`（LWG4476）和 `static_thread_pool` 的调度改为不会失败，可以作为它们的启动调度器。已完成。
  - C1（`lexec/coro/`，需要 co2）：`as_awaitable(sndr, promise)`、`with_awaitable_senders<P>` 和 `as_sender(awaitable)`；协程桥等待 sender 时改用与它相同的 awaiter。已完成；`coro::scheduler` 也改为不会失败的调度，`coro::as_sender` 扩展到任意 co2 awaitable。
  - C2（`lexec/coro/`）：`task<T, Environment>`。默认在 `task_scheduler` 上启动，每次等待都经过 `affine`，`start_scheduler_type` 为 `inline_scheduler` 时不经过；在 `inline_scheduler` 上直接等待 co2 awaitable 时，promise 提供 co2 的 `get_stop_token()`，第一次询问时才建 `co2::stop_source` 并转发 task 的停止请求。已完成。
- 已知约束：co2 的挂起点不能在 `try` 里，所以协程体内捕获不到被等待 sender 的错误，`set_error` 直接结束 task；co2 的错误通道固定为 `co2::Error`，带类型的错误由 awaiter 交给 promise 的 `take_awaited_error`，再经错误通道结束协程；awaiter 槽的大小由 promise 的 `await_storage_size` 告诉 co2。
- 验收：C0 的调度与 bulk 测试、`task_scheduler` 对 lexec 调度器不分配的测试；C1、C2 各自的值、错误、停止通道测试，以及在 `run_loop`、线程池之间往返后回到启动调度器的测试。

## 风险

- **编译时间**：C++17 的 SFINAE 比 concepts 更贵，从阶段 1 起持续记录。
- **stop token 的并发正确性**：回调正在另一个线程执行时，注销方必须等待其完成。
- **同步完成的栈深度**：inline 完成时每一步都在前一步的完成里执行。普通管道的深度由它的长度决定，是静态的；循环的深度随迭代增长，阶段 5 的循环算法经 trampoline 限制。用户借助 `any_sender_of` 与 `let_value` 自己递归构造的循环不经过 trampoline，需要自己在每一轮前 `schedule(trampoline_scheduler{})`。
- **类型名的超线性增长**：同一类型在模板实参里重复出现，会让嵌套类型的名字逐层翻倍，编译内存随之指数增长；阶段 1 的 GCC 调试信息和阶段 2 的 `let` 接收者都出现过。深层嵌套的编译时间探针和每个编译进程的内存上限用来及早发现它。
