# sync

可选的同步原语，位于 `extras`：

```text
extras/sync/lib/mutex.ski   mutex[T]
```

## mutex[T]

线程共享的带锁单元，由容量为 1 的 Channel 令牌实现：

```ski
import std;
import sync.mutex as mutex;

let m = mutex.new(0);
m.lock(func(v) { return v + 1; });   // 1
m.get();                            // 1
m.set(5);
```

宏形式（定义在应用侧，因为宏导入目前只在项目根目录内解析）：

```ski
macro lock(target: ident, body: block) {
  #target.lock(func(#target) {
    do { #body };
    return #target;
  });
}

macro lock_as(target: expr, name: ident, body: block) {
  #target.lock(func(#name) {
    do { #body };
    return #name;
  });
}

lock!(m) { m = m + 1; }
lock_as!(state.cache["hits"], hits) { hits = hits + 1; }
```

## 语义

- `T` 必须是可跨线程传输的 data-only 值；
- 同一时刻只有一个持有者；
- 非重入：嵌套锁同一个 mutex 会死锁；
- 只支持同一进程内的线程；
- 跨线程传递使用 `mutex.handles(m)` 与 `mutex.from_handles(...)`，
  通过 Message handles 传输两个 endpoint。

## 示例：多个 worker 共享计数

```ski
let m = mutex.new(0);
let handles = mutex.handles(m);
let worker = func(ctx) {
  let inner = mutex.from_handles(ctx.handles["send"], ctx.handles["recv"]);
  inner.lock(func(v) { return v + 1; });
};
let t = std.thread.spawn_function(worker,
  std.thread.Message.from({}, handles));
t.join();
m.get();
```

## 注意

这是基于 Channel 的轻量实现，适合计数器和短临界区；每个 lock 有
send/recv 开销。复杂共享状态仍建议 owner 线程 + 消息协议。
