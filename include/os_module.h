#pragma once

// os 模块的源码：import os; 时与用户文件一同编译。__os_* 由运行时提供（runtime/vlang_os.c）
inline const char* const osModuleSource = R"vlang(
// error.kind() 的取值，与 vlang_os_error_kind 一致
pub enum Kind { OTHER, NOT_FOUND, EXISTS, PERMISSION, NOT_DIR, IS_DIR, NOT_EMPTY, INVALID, INTERRUPTED, BROKEN_PIPE, NO_SPACE, WOULD_BLOCK }

// 采用 Linux 的编号；其他系统由运行时转换
pub enum Signal {
    SIGHUP = 1, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGKILL, SIGUSR1, SIGSEGV, SIGUSR2,
    SIGPIPE, SIGALRM, SIGTERM, SIGSTKFLT, SIGCHLD, SIGCONT, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU, SIGURG, SIGXCPU,
    SIGXFSZ, SIGVTALRM, SIGPROF, SIGWINCH, SIGIO, SIGPWR, SIGSYS
}

pub class Error extends error {
    let number: readonly int;
    Error(what: string, number: int) {
        super(f"{what}: {__os_strerror(number)}");
        this.number = number;
    }
    override func kind() -> int { return __os_error_kind(this.number); }
}

func __fail(what: string) -> error { return new Error(what, __os_errno()); }

func __check(what: string, result: int) -> error {
    if (result < 0) { return __fail(what); }
    return nil;
}

// ===== 环境 =====

pub func args() -> vector<string> { return __os_args(); }
pub func env(name: string) -> string { return __os_getenv(name); }
pub func environ() -> vector<string> { return __os_environ(); }
pub func set_env(name: string, value: string) -> error { return __check(name, __os_setenv(name, value)); }
pub func pid() -> int { return __os_getpid(); }
pub func uid() -> int { return __os_getuid(); }
pub func user_name(uid: int) -> string { return __os_user_name(uid); }
pub func group_name(gid: int) -> string { return __os_group_name(gid); }
pub func chdir(path: string) -> error { return __check(path, __os_chdir(path)); }
pub func exit(code: int) -> void { __os_exit(code); }

pub func cwd() -> (string, error) {
    let path = __os_getcwd();
    if (path.len() == 0) { return "", __fail("cwd"); }
    return path, nil;
}

// ===== 文件 =====

pub class File {
    let name: string;
    let handle: i64;

    File(name: string, handle: i64) { this.name = name; this.handle = handle; }
    ~File() { this.close(); }

    // 至多 max 字节，有数据就返回；输入结束时得到空串
    func read(max: int) -> (string, error) {
        let data = __os_file_read(this.handle, max);
        if (!__last_ok()) { return "", __fail(this.name); }
        return data, nil;
    }
    func read_all() -> (string, error) {
        let data = __os_file_read_all(this.handle);
        if (!__last_ok()) { return "", __fail(this.name); }
        return data, nil;
    }
    // let line, ok = file.readln(); 输入结束时 ok 为 false
    func readln() -> (string, bool) {
        let line = __os_file_readln(this.handle);
        return line, __last_ok();
    }
    func write(data: string) -> error { return __check(this.name, __os_file_write(this.handle, data)); }
    func read_into(buf: span<byte>) -> (int, error) {
        let n = __os_file_read_into(this.handle, buf);
        if (n < 0) { return 0, __fail(this.name); }
        return n, nil;
    }
    func write_bytes(data: span<readonly byte>) -> error {
        return __check(this.name, __os_file_write_bytes(this.handle, data));
    }
    func seek(offset: i64) -> error { return __check(this.name, __os_file_seek(this.handle, offset)); }
    func flush() -> error { return __check(this.name, __os_file_flush(this.handle)); }
    func is_terminal() -> bool { return __os_file_is_terminal(this.handle); }
    // 底层的文件描述符，可交给 sys 模块或 C；文件仍归这个对象所有，关闭时一并关闭
    func fd() -> int { return __os_file_fd(this.handle); }
    func close() -> void {
        __os_file_close(this.handle);
        this.handle = 0;
    }
}

pub func stdin() -> File { return new File("stdin", __os_stdio(0)); }
pub func stdout() -> File { return new File("stdout", __os_stdio(1)); }
pub func stderr() -> File { return new File("stderr", __os_stdio(2)); }

// 把已有的文件描述符（例如 sys 模块得到的）包成 File；File 取得它的所有权，关闭或销毁时关闭它
pub func from_fd(fd: int, name: string) -> (File, error) {
    let handle = __os_from_fd(fd);
    if (handle == 0) { return nil, __fail(name); }
    return new File(name, handle), nil;
}

// mode："r" 读取，"w" 清空后写入，"a" 追加，"r+" 读写
pub func open(path: string, mode: string) -> (File, error) {
    let handle = __os_open(path, mode);
    if (handle == 0) { return nil, __fail(path); }
    return new File(path, handle), nil;
}

pub func read_file(path: string) -> (string, error) {
    let file = try open(path, "r");
    defer file.close();
    return file.read_all();
}

pub func write_file(path: string, data: string) -> error {
    let file = try open(path, "w");
    defer file.close();
    return file.write(data);
}

pub func append_file(path: string, data: string) -> error {
    let file = try open(path, "a");
    defer file.close();
    return file.write(data);
}

pub class Stat {
    let size: i64;
    let mode: int;      // 权限位，如 0644
    let type: byte;     // 'f' 文件 'd' 目录 'l' 符号链接 'c' 'b' 设备 'p' 管道 's' 套接字
    let uid: int;
    let gid: int;
    let links: i64;
    let inode: i64;
    let device: i64;
    let rdevice: i64;   // 设备文件自身的编号
    let blocks: i64;    // 512 字节为单位
    let atime: i64;     // 1970 年以来的秒数
    let mtime: i64;
    let ctime: i64;

    func is_file() -> bool { return this.type == 'f'; }
    func is_dir() -> bool { return this.type == 'd'; }
    func is_symlink() -> bool { return this.type == 'l'; }
}

func __stat(path: string, follow: bool) -> (Stat, error) {
    if (__os_stat(path, follow) < 0) { return nil, __fail(path); }
    let st = new Stat();
    st.size = __os_stat_field(0);
    st.mode = __os_stat_field(1);
    st.type = __os_stat_field(2);
    st.uid = __os_stat_field(3);
    st.gid = __os_stat_field(4);
    st.links = __os_stat_field(5);
    st.inode = __os_stat_field(6);
    st.device = __os_stat_field(7);
    st.rdevice = __os_stat_field(8);
    st.blocks = __os_stat_field(9);
    st.atime = __os_stat_field(10);
    st.mtime = __os_stat_field(11);
    st.ctime = __os_stat_field(12);
    return st, nil;
}

pub func stat(path: string) -> (Stat, error) { return __stat(path, true); }
pub func lstat(path: string) -> (Stat, error) { return __stat(path, false); } // 不跟随符号链接
pub func exists(path: string) -> bool { return __os_stat(path, true) == 0; }
pub func is_dir(path: string) -> bool { return __os_stat(path, true) == 0 && __os_stat_field(2) == 'd'; }

// 目录中的名称，已排序，不含 . 与 ..
pub func list_dir(path: string) -> (vector<string>, error) {
    let names = __os_list_dir(path);
    if (!__last_ok()) { return [], __fail(path); }
    return names, nil;
}

pub func mkdir(path: string) -> error { return __check(path, __os_mkdir(path)); }
pub func remove(path: string) -> error { return __check(path, __os_remove(path)); } // 文件或空目录
pub func rename(from: string, to: string) -> error { return __check(from, __os_rename(from, to)); }
pub func chmod(path: string, mode: int) -> error { return __check(path, __os_chmod(path, mode)); }
pub func chown(path: string, uid: int, gid: int) -> error { return __check(path, __os_chown(path, uid, gid)); }
pub func symlink(target: string, path: string) -> error { return __check(path, __os_symlink(target, path)); }
pub func link(target: string, path: string) -> error { return __check(path, __os_link(target, path)); }
pub func set_times(path: string, atime: i64, mtime: i64) -> error { return __check(path, __os_set_times(path, atime, mtime)); }

pub func readlink(path: string) -> (string, error) {
    let target = __os_readlink(path);
    if (!__last_ok()) { return "", __fail(path); }
    return target, nil;
}

// ===== 进程 =====

pub class Process {
    let name: string;
    let pid: int;
    let status: int;
    let done: bool;

    Process(name: string, pid: int) { this.name = name; this.pid = pid; }

    // 等待结束并返回退出码；被信号终止时为 128 + 信号编号
    func wait() -> (int, error) {
        if (!this.done) {
            let status = __os_wait(this.pid);
            if (status < 0) { return 0, __fail(this.name); }
            this.status = status;
            this.done = true;
        }
        return this.status, nil;
    }
    func kill(signal: int) -> error { return __check(this.name, __os_kill(this.pid, signal)); }
}

// 启动程序而不等待；input / output 为 nil 时沿用当前进程的标准输入输出
pub func start(command: vector<string>, input: File, output: File) -> (Process, error) {
    if (command.len() == 0) { return nil, error("empty command"); }
    let from: i64 = 0;
    let to: i64 = 0;
    if (input != nil) { from = input.handle; }
    if (output != nil) { to = output.handle; }
    let pid = __os_start(command, from, to);
    if (pid < 0) { return nil, __fail(command[0]); }
    return new Process(command[0], pid), nil;
}

// 运行程序直到结束，返回退出码
pub func run(command: vector<string>) -> (int, error) {
    let process = try start(command, nil, nil);
    return process.wait();
}

// 运行程序并返回其标准输出；退出码不为 0 时同时返回 error
pub func output(command: vector<string>) -> (string, error) {
    let reader, writer = try pipe();
    defer reader.close();
    defer writer.close();
    let process = try start(command, nil, writer);
    writer.close();
    let text = try reader.read_all();
    let status = try process.wait();
    if (status != 0) { return text, error(f"{command[0]}: exit status {status}"); }
    return text, nil;
}

// 管道的读端与写端
pub func pipe() -> (File, File, error) {
    let reader = __os_pipe();
    if (reader == 0) { return nil, nil, __fail("pipe"); }
    return new File("pipe", reader), new File("pipe", __os_pipe_writer()), nil;
}

pub func kill(pid: int, signal: int) -> error { return __check(f"{pid}", __os_kill(pid, signal)); }

// 之后收到的这些信号不再终止程序，而是送入返回的 channel
pub func signals(list: vector<int>) -> channel<int, 16> {
    let received: channel<int, 16>;
    for signal in list { __os_notify(received, signal); }
    return received;
}

// ===== 终端 =====

// 列数与行数
pub func terminal_size() -> (int, int, error) {
    let size = __os_terminal_size();
    if (size < 0) { return 0, 0, __fail("terminal"); }
    return size >> 16, size & 65535, nil;
}

// 逐键读取：不回显、不等待换行。退出程序时自动恢复
pub func raw_mode() -> error { return __check("terminal", __os_raw_mode(true)); }
pub func restore_mode() -> void { __os_raw_mode(false); }
)vlang";

// sys 模块的源码：import sys; 时编译。__sys_* 由运行时提供（runtime/vlang_os.c 末尾）
// 常量采用 Linux 的编号，其他系统由运行时转换；只有 Linux（含 vOS）提供的功能在别处以 ENOSYS 失败
inline const char* const sysModuleSource = R"vlang(
// error.kind() 的取值，与 os 模块相同：非阻塞的读写没有数据时是 WOULD_BLOCK，被信号打断是 INTERRUPTED
pub enum Kind { OTHER, NOT_FOUND, EXISTS, PERMISSION, NOT_DIR, IS_DIR, NOT_EMPTY, INVALID, INTERRUPTED, BROKEN_PIPE, NO_SPACE, WOULD_BLOCK }

pub class Error extends error {
    let number: readonly int;
    Error(what: string, number: int) {
        super(f"{what}: {__os_strerror(number)}");
        this.number = number;
    }
    override func kind() -> int { return __os_error_kind(this.number); }
}

func __fail(what: string) -> error { return new Error(what, __os_errno()); }

func __check(what: string, result: int) -> error {
    if (result < 0) { return __fail(what); }
    return nil;
}

func __flag(on: bool) -> int {
    if (on) { return 1; }
    return 0;
}

// ===== 文件描述符 =====

pub func close(fd: int) -> error { return __check("close", __sys_close(fd)); }
pub func read(fd: int, buf: span<byte>) -> (int, error) {
    let n = __sys_read(fd, buf);
    if (n < 0) { return 0, __fail("read"); }
    return int(n), nil;
}
pub func write(fd: int, data: span<readonly byte>) -> (int, error) {
    let n = __sys_write(fd, data);
    if (n < 0) { return 0, __fail("write"); }
    return int(n), nil;
}
pub func ftruncate(fd: int, len: i64) -> error { return __check("ftruncate", __sys_ftruncate(fd, len)); }

// fcntl 的 cmd 与 arg 原样交给系统（数值随系统而定）；常用的设置用下面的函数
pub func fcntl(fd: int, cmd: int, arg: i64) -> (int, error) {
    let r = __sys_fcntl(fd, cmd, arg);
    if (r < 0) { return 0, __fail("fcntl"); }
    return r, nil;
}
pub func set_nonblocking(fd: int, on: bool) -> error { return __check("fcntl", __sys_set_nonblocking(fd, __flag(on))); }
pub func set_cloexec(fd: int, on: bool) -> error { return __check("fcntl", __sys_set_cloexec(fd, __flag(on))); }

pub const F_SEAL_SEAL = 1;
pub const F_SEAL_SHRINK = 2;
pub const F_SEAL_GROW = 4;
pub const F_SEAL_WRITE = 8;
pub func add_seals(fd: int, seals: int) -> error { return __check("add_seals", __sys_add_seals(fd, seals)); }
pub func get_seals(fd: int) -> (int, error) {
    let r = __sys_get_seals(fd);
    if (r < 0) { return 0, __fail("get_seals"); }
    return r, nil;
}

pub const IOC_NONE = 0;
// arg 是整数，或用 addr_of(x).addr() / span.raw_ptr().addr() 得到的地址
pub func ioctl(fd: int, request: u64, arg: u64) -> (int, error) {
    let r = __sys_ioctl(fd, i64(request), i64(arg));
    if (r < 0) { return 0, __fail("ioctl"); }
    return r, nil;
}

// ===== 内存映射 =====

pub const PROT_NONE = 0;
pub const PROT_READ = 1;
pub const PROT_WRITE = 2;
pub const MAP_SHARED = 1;
pub const MAP_PRIVATE = 2;
pub const MAP_ANONYMOUS = 0x20;

// 映射的内存在 addr 开始的 len 字节；unmap() 或对象销毁时解除映射。
// 取得视图：unsafe { let px = rawptr<u32>(m.addr).as_span(m.len / 4); }，视图不能比映射活得久
pub class Mapping {
    let addr: u64;
    let len: i64;
    Mapping(addr: u64, len: i64) { this.addr = addr; this.len = len; }
    ~Mapping() { this.unmap(); }
    // 映射的内存作为字节视图；span 持有这个 Mapping，所以可以返回、保存在局部变量里。
    // 其他元素类型：unsafe { rawptr<u32>(m.addr).as_span(m.len / 4, m) }
    func bytes() -> span<byte> {
        unsafe { return rawptr<byte>(this.addr).as_span(this.len, this); }
    }
    func unmap() {
        if (this.addr != 0) {
            __sys_munmap(i64(this.addr), this.len);
            this.addr = 0;
        }
    }
}

// fd 为 -1 且 flags 含 MAP_ANONYMOUS 时映射匿名内存
pub func mmap(fd: int, len: i64, prot: int, flags: int, offset: i64) -> (Mapping, error) {
    let addr = __sys_mmap(len, prot, flags, fd, offset);
    if (addr == -1) { return nil, __fail("mmap"); }
    return new Mapping(u64(addr), len), nil;
}

// ===== 等待多个描述符 =====

pub const POLLIN = 0x1;
pub const POLLPRI = 0x2;
pub const POLLOUT = 0x4;
pub const POLLERR = 0x8;
pub const POLLHUP = 0x10;
pub const POLLNVAL = 0x20;

// 布局与 C 的 struct pollfd 相同
pub struct PollFd {
    let fd: int;
    let events: i16;
    let revents: i16;
}

// 返回就绪的个数；timeout_ms 为 -1 时一直等待
pub func poll(fds: span<PollFd>, timeout_ms: int) -> (int, error) {
    let addr: u64 = 0;
    unsafe { addr = fds.raw_ptr().addr(); }
    let r = __sys_poll(i64(addr), i64(fds.len()), timeout_ms);
    if (r < 0) { return 0, __fail("poll"); }
    return r, nil;
}

pub const EPOLLIN = 0x1;
pub const EPOLLPRI = 0x2;
pub const EPOLLOUT = 0x4;
pub const EPOLLERR = 0x8;
pub const EPOLLHUP = 0x10;
pub const EPOLLRDHUP = 0x2000;
pub const EPOLLET = 0x80000000;
pub const EPOLL_CTL_ADD = 1;
pub const EPOLL_CTL_DEL = 2;
pub const EPOLL_CTL_MOD = 3;

pub struct EpollEvent {
    let events: u32;
    let data: u64;
}

// 只在 Linux（含 vOS）上可用；描述符带 close-on-exec
pub func epoll_create() -> (int, error) {
    let fd = __sys_epoll_create();
    if (fd < 0) { return -1, __fail("epoll_create"); }
    return fd, nil;
}
pub func epoll_ctl(epfd: int, op: int, fd: int, events: u32, data: u64) -> error {
    return __check("epoll_ctl", __sys_epoll_ctl(epfd, op, fd, i64(events), i64(data)));
}
// 一次至多取 64 个事件
pub func epoll_wait(epfd: int, events: span<EpollEvent>, timeout_ms: int) -> (int, error) {
    let addr: u64 = 0;
    unsafe { addr = events.raw_ptr().addr(); }
    let r = __sys_epoll_wait(epfd, i64(addr), i64(events.len()), timeout_ms);
    if (r < 0) { return 0, __fail("epoll_wait"); }
    return r, nil;
}

// ===== memfd、eventfd、timerfd（只在 Linux 上可用，描述符都带 close-on-exec） =====

pub const MFD_ALLOW_SEALING = 2;
pub func memfd_create(name: string, flags: int) -> (int, error) {
    let fd = __sys_memfd_create(name, flags);
    if (fd < 0) { return -1, __fail("memfd_create"); }
    return fd, nil;
}

pub const EFD_SEMAPHORE = 1;
pub const EFD_NONBLOCK = 0x800;
// 读写都是 8 字节的计数（span<byte> 的 read_u64 / write_u64）
pub func eventfd(initial: int, flags: int) -> (int, error) {
    let fd = __sys_eventfd(initial, flags);
    if (fd < 0) { return -1, __fail("eventfd"); }
    return fd, nil;
}

pub const TFD_NONBLOCK = 0x800;
// 基于单调时钟；读出 8 字节的到期次数
pub func timerfd_create(flags: int) -> (int, error) {
    let fd = __sys_timerfd_create(flags);
    if (fd < 0) { return -1, __fail("timerfd_create"); }
    return fd, nil;
}
// initial_ns 后第一次到期，之后每 interval_ns 一次（0 表示只一次）；initial_ns 为 0 时停止
pub func timerfd_set(fd: int, initial_ns: i64, interval_ns: i64) -> error {
    return __check("timerfd_set", __sys_timerfd_set(fd, initial_ns, interval_ns));
}

// CLOCK_MONOTONIC，纳秒
pub func monotonic_ns() -> i64 { return __sys_monotonic_ns(); }

// ===== Unix 域套接字 =====

pub const SOCK_STREAM = 1;
pub const SOCK_DGRAM = 2;
pub const SOCK_SEQPACKET = 5;

// 绑定到 path 并开始监听（path 已存在时失败，需要先删掉）
pub func unix_listen(path: string, type: int) -> (int, error) {
    let fd = __sys_unix_listen(path, type, 64);
    if (fd < 0) { return -1, __fail(path); }
    return fd, nil;
}
pub func unix_connect(path: string, type: int) -> (int, error) {
    let fd = __sys_unix_connect(path, type);
    if (fd < 0) { return -1, __fail(path); }
    return fd, nil;
}
pub func accept(fd: int) -> (int, error) {
    let client = __sys_accept(fd);
    if (client < 0) { return -1, __fail("accept"); }
    return client, nil;
}
pub func socketpair(type: int) -> (int, int, error) {
    let pair = __sys_socketpair(type);
    if (pair == -1) { return -1, -1, __fail("socketpair"); }
    return int(pair & 0xffffffff), int(pair >> 32), nil;
}

// 发送 data，并附带 fds（SCM_RIGHTS，至多 32 个）；data 为空时发送一个 0 字节
pub func send_fds(fd: int, data: span<readonly byte>, fds: span<readonly int>) -> (int, error) {
    let addr: u64 = 0;
    unsafe { addr = fds.raw_ptr().addr(); }
    let n = __sys_send_fds(fd, data, i64(addr), i64(fds.len()));
    if (n < 0) { return 0, __fail("sendmsg"); }
    return int(n), nil;
}

// 返回收到的字节数和描述符个数；描述符写入 fds 的开头（放不下的会被关闭），都带 close-on-exec
pub func recv_fds(fd: int, buf: span<byte>, fds: span<int>) -> (int, int, error) {
    let addr: u64 = 0;
    unsafe { addr = fds.raw_ptr().addr(); }
    let n = __sys_recv_fds(fd, buf, i64(addr), i64(fds.len()));
    if (n < 0) { return 0, 0, __fail("recvmsg"); }
    return int(n), __sys_received_fds(), nil;
}
)vlang";

// 内置模块 testing：给 vlangc test 的测试函数用的检查函数，失败时返回描述问题的 error
inline const char* const testingModuleSource = R"vlang(
// 条件不成立时返回 error(what)
pub func expect(ok: bool, what: string) -> error {
    if (ok) { return nil; }
    return new error(what);
}

// got 与 want 不相等时返回 "what: got X, want Y"
pub func equal<T>(got: T, want: T, what: string) -> error {
    if (got == want) { return nil; }
    return new error(f"{what}: got {got}, want {want}");
}

// err 不是 nil 时返回带上 what 的 error
pub func ok(err: error, what: string) -> error {
    if (err == nil) { return nil; }
    return new error(f"{what}: {err}");
}

// 让测试失败
pub func fail(what: string) -> error { return new error(what); }
)vlang";
