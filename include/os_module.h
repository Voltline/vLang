#pragma once

// os 模块的源码：import os; 时与用户文件一同编译。__os_* 由运行时提供（runtime/vlang_os.c）
inline const char* const osModuleSource = R"vlang(
// error.kind() 的取值，与 vlang_os_error_kind 一致
enum Kind { OTHER, NOT_FOUND, EXISTS, PERMISSION, NOT_DIR, IS_DIR, NOT_EMPTY, INVALID, INTERRUPTED, BROKEN_PIPE, NO_SPACE }

// 采用 Linux 的编号；其他系统由运行时转换
enum Signal {
    SIGHUP = 1, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGKILL, SIGUSR1, SIGSEGV, SIGUSR2,
    SIGPIPE, SIGALRM, SIGTERM, SIGSTKFLT, SIGCHLD, SIGCONT, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU, SIGURG, SIGXCPU,
    SIGXFSZ, SIGVTALRM, SIGPROF, SIGWINCH, SIGIO, SIGPWR, SIGSYS
}

class Error extends error {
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

func args() -> vector<string> { return __os_args(); }
func env(name: string) -> string { return __os_getenv(name); }
func environ() -> vector<string> { return __os_environ(); }
func set_env(name: string, value: string) -> error { return __check(name, __os_setenv(name, value)); }
func pid() -> int { return __os_getpid(); }
func uid() -> int { return __os_getuid(); }
func user_name(uid: int) -> string { return __os_user_name(uid); }
func group_name(gid: int) -> string { return __os_group_name(gid); }
func chdir(path: string) -> error { return __check(path, __os_chdir(path)); }
func exit(code: int) -> void { __os_exit(code); }

func cwd() -> (string, error) {
    let path = __os_getcwd();
    if (path.len() == 0) { return "", __fail("cwd"); }
    return path, nil;
}

// ===== 文件 =====

class File {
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
    func close() -> void {
        __os_file_close(this.handle);
        this.handle = 0;
    }
}

func stdin() -> File { return new File("stdin", __os_stdio(0)); }
func stdout() -> File { return new File("stdout", __os_stdio(1)); }
func stderr() -> File { return new File("stderr", __os_stdio(2)); }

// mode："r" 读取，"w" 清空后写入，"a" 追加，"r+" 读写
func open(path: string, mode: string) -> (File, error) {
    let handle = __os_open(path, mode);
    if (handle == 0) { return nil, __fail(path); }
    return new File(path, handle), nil;
}

func read_file(path: string) -> (string, error) {
    let file = try open(path, "r");
    defer file.close();
    return file.read_all();
}

func write_file(path: string, data: string) -> error {
    let file = try open(path, "w");
    defer file.close();
    return file.write(data);
}

func append_file(path: string, data: string) -> error {
    let file = try open(path, "a");
    defer file.close();
    return file.write(data);
}

class Stat {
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

func stat(path: string) -> (Stat, error) { return __stat(path, true); }
func lstat(path: string) -> (Stat, error) { return __stat(path, false); } // 不跟随符号链接
func exists(path: string) -> bool { return __os_stat(path, true) == 0; }
func is_dir(path: string) -> bool { return __os_stat(path, true) == 0 && __os_stat_field(2) == 'd'; }

// 目录中的名称，已排序，不含 . 与 ..
func list_dir(path: string) -> (vector<string>, error) {
    let names = __os_list_dir(path);
    if (!__last_ok()) { return [], __fail(path); }
    return names, nil;
}

func mkdir(path: string) -> error { return __check(path, __os_mkdir(path)); }
func remove(path: string) -> error { return __check(path, __os_remove(path)); } // 文件或空目录
func rename(from: string, to: string) -> error { return __check(from, __os_rename(from, to)); }
func chmod(path: string, mode: int) -> error { return __check(path, __os_chmod(path, mode)); }
func chown(path: string, uid: int, gid: int) -> error { return __check(path, __os_chown(path, uid, gid)); }
func symlink(target: string, path: string) -> error { return __check(path, __os_symlink(target, path)); }
func link(target: string, path: string) -> error { return __check(path, __os_link(target, path)); }
func set_times(path: string, atime: i64, mtime: i64) -> error { return __check(path, __os_set_times(path, atime, mtime)); }

func readlink(path: string) -> (string, error) {
    let target = __os_readlink(path);
    if (!__last_ok()) { return "", __fail(path); }
    return target, nil;
}

// ===== 进程 =====

class Process {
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
func start(command: vector<string>, input: File, output: File) -> (Process, error) {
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
func run(command: vector<string>) -> (int, error) {
    let process = try start(command, nil, nil);
    return process.wait();
}

// 运行程序并返回其标准输出；退出码不为 0 时同时返回 error
func output(command: vector<string>) -> (string, error) {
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
func pipe() -> (File, File, error) {
    let reader = __os_pipe();
    if (reader == 0) { return nil, nil, __fail("pipe"); }
    return new File("pipe", reader), new File("pipe", __os_pipe_writer()), nil;
}

func kill(pid: int, signal: int) -> error { return __check(f"{pid}", __os_kill(pid, signal)); }

// 之后收到的这些信号不再终止程序，而是送入返回的 channel
func signals(list: vector<int>) -> channel<int, 16> {
    let received: channel<int, 16>;
    for signal in list { __os_notify(received, signal); }
    return received;
}

// ===== 终端 =====

// 列数与行数
func terminal_size() -> (int, int, error) {
    let size = __os_terminal_size();
    if (size < 0) { return 0, 0, __fail("terminal"); }
    return size >> 16, size & 65535, nil;
}

// 逐键读取：不回显、不等待换行。退出程序时自动恢复
func raw_mode() -> error { return __check("terminal", __os_raw_mode(true)); }
func restore_mode() -> void { __os_raw_mode(false); }
)vlang";
