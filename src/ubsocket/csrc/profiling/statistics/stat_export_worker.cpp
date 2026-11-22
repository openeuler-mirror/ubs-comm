/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 *
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include "stat_export_worker.h"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <locale>
#include <map>
#include <regex>
#include <sstream>
#include <system_error>

#include "common/ubsocket_logger.h"
#include "common/ubsocket_scope_exit.h"
#include "stat_collector.h"
#include "stat_counters.h"
#include "stat_data.h"
#include "stat_format.h"
#include "under_api/dl_libc_api.h"

namespace ock {
namespace ubs {

StatExportWorker &StatExportWorker::Instance()
{
    static StatExportWorker exporter;
    return exporter;
}

StatExportWorker::~StatExportWorker()
{
    StopWorker();
}

void StatExportWorker::Start(uint64_t intervalSeconds, const std::string &outputDir)
{
    auto &exporter = Instance();
    std::lock_guard<std::mutex> lifecycle(exporter.lifecycle_mutex_);
    if (exporter.running_ || intervalSeconds == 0) {
        return;
    }
    exporter.interval_seconds_ = intervalSeconds;
    exporter.output_dir_ = outputDir.empty() ? "/tmp/ubsocket/log" : outputDir;
    exporter.next_error_log_ = {};
    try {
        exporter.CreateDirectory(exporter.output_dir_);
    } catch (const std::exception &e) {
        UBS_VLOG_ERR("Could not create stat export directory, path=%s, error=%s. "
                     "The exporter did not start. Check directory access and restart the process.",
                     exporter.output_dir_.c_str(), e.what());
        return;
    }

    struct stat info {};
    const int statRet = stat(exporter.output_dir_.c_str(), &info);
    if (statRet != 0 || !S_ISDIR(info.st_mode)) {
        const int statErrno = statRet != 0 ? errno : ENOTDIR;
        UBS_VLOG_ERR("Stat export directory is unavailable. State: path=%s, errno=%d. "
                     "Impact: the background file exporter did not start. "
                     "Action: set UBS_STAT_FILE_PATH to a writable directory and restart the process.",
                     exporter.output_dir_.c_str(), statErrno);
        return;
    }

    exporter.running_ = true;
    try {
        exporter.event_loop_ = std::thread(&StatExportWorker::Run, &exporter);
    } catch (const std::exception &e) {
        exporter.running_ = false;
        UBS_VLOG_ERR("Failed to start stat exporter thread. State: path=%s, error=%s. "
                     "Impact: periodic stat files will not be written. "
                     "Action: check process thread and memory limits, then restart the process.",
                     exporter.output_dir_.c_str(), e.what());
    }
}

void StatExportWorker::Stop()
{
    Instance().StopWorker();
}

void StatExportWorker::StopWorker()
{
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
    }
    cv_.notify_all();
    if (event_loop_.joinable()) {
        event_loop_.join();
    }
}

void StatExportWorker::Run()
{
    while (running_) {
        try {
            ExportStatFiles();
        } catch (const std::exception &e) {
            LogFailure(e.what());
        }

        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock, std::chrono::seconds(interval_seconds_), [this] { return !running_; });
    }
}

void StatExportWorker::ExportStatFiles()
{
    StatCounters::UpdateReTxCount();
    CLIMessageBuffer message;
    if (!CollectStat(message)) {
        LogFailure("CollectStat could not produce a complete response");
        return;
    }
    const auto &header = *static_cast<const StatDataHeader *>(message.Data());
    std::string iobuf;
    if (CollectIobuf(iobuf) != 0) {
        iobuf = "iobuf: N/A\n";
    }

    std::ostringstream json;
    json.imbue(std::locale::classic());
    OutputKpiJson(json, header);
    OutputStat("ubsocket_kpi", ".json", json.str() + '\n');
    OutputStat("ubsocket_stats", ".txt",
               "==================== " + StatTime(header.sample_time) + " ====================\n" +
                   FormatStat(message, false) + '\n' + iobuf + '\n');
}

void StatExportWorker::CreateDirectory(const std::string &path)
{
    if (path.empty()) {
        return;
    }

    constexpr mode_t DEFAULT_DIR_PERMISSION = 0750;
    std::string tmpStr = path;

    for (size_t i = 1; i < tmpStr.size(); ++i) {
        if (tmpStr[i] == '/') {
            tmpStr[i] = '\0';
            if (mkdir(tmpStr.c_str(), DEFAULT_DIR_PERMISSION) != 0 && errno != EEXIST) {
                throw std::system_error(errno, std::generic_category(), "mkdir " + std::string(tmpStr.c_str()));
            }
            tmpStr[i] = '/';
        }
    }
    if (mkdir(tmpStr.c_str(), DEFAULT_DIR_PERMISSION) != 0 && errno != EEXIST) {
        throw std::system_error(errno, std::generic_category(), "mkdir " + tmpStr);
    }
}

namespace {
using StatHistory = std::map<std::string, std::string>;

bool LockStatWriter(int lock, const std::string &path, const std::atomic<bool> &running)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (flock(lock, LOCK_EX | LOCK_NB) != 0) {
        const int lockErrno = errno;
        if (!running) {
            return false;
        }
        if (lockErrno != EWOULDBLOCK && lockErrno != EINTR) {
            throw std::system_error(lockErrno, std::generic_category(), "flock " + path);
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::system_error(ETIMEDOUT, std::generic_category(), "flock " + path);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return running;
}

int OpenStatWriter(const std::string &path)
{
    const int fd = LibcApi::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        throw std::system_error(errno, std::generic_category(), "open " + path);
    }
    return fd;
}

void RemoveStatFile(const std::string &path)
{
    if (unlink(path.c_str()) != 0 && errno != ENOENT) {
        throw std::system_error(errno, std::generic_category(), "unlink " + path);
    }
}

void RemoveStatArchive(const std::string &path)
{
    RemoveStatFile(path + ".pending");
    RemoveStatFile(path + ".gz");
}

bool StatFileExists(const std::string &path)
{
    struct stat info {};
    if (lstat(path.c_str(), &info) != 0) {
        if (errno == ENOENT) {
            return false;
        }
        throw std::system_error(errno, std::generic_category(), "lstat " + path);
    }
    if (!S_ISREG(info.st_mode)) {
        throw std::system_error(EINVAL, std::generic_category(), "expected a regular file " + path);
    }
    return true;
}

StatHistory ReadStatHistory(const std::string &directory, const std::string &prefix)
{
    DIR *dir = opendir(directory.c_str());
    if (dir == nullptr) {
        throw std::system_error(errno, std::generic_category(), "opendir " + directory);
    }
    auto closeDir = MakeScopeExit([&] { closedir(dir); });
    const std::regex suffix(R"(([0-9]{8}-[0-9]{6})(\.([0-9]{9}))?\.(pending|gz|gz\.tmp))");
    StatHistory history;
    for (;;) {
        errno = 0;
        const auto *entry = readdir(dir);
        if (entry == nullptr) {
            if (errno != 0) {
                throw std::system_error(errno, std::generic_category(), "readdir " + directory);
            }
            break;
        }
        const std::string name(entry->d_name);
        if (name.compare(0, prefix.size() + 1, prefix + '.') != 0) {
            continue;
        }
        const auto tail = name.substr(prefix.size() + 1);
        std::smatch match;
        if (!std::regex_match(tail, match, suffix)) {
            continue;
        }
        const auto path = directory + '/' + name;
        if (StatFileExists(path)) {
            const auto key = match[1].str() + (match[3].matched ? match[3].str() : "000000000");
            history[key] = path.substr(0, path.size() - match[4].length() - 1);
        }
    }
    return history;
}

struct AppendState {
    dev_t device;
    ino_t inode;
    off_t offset;
};

struct stat ReadRegularFileStat(int fd, const std::string &path)
{
    struct stat info {};
    if (fstat(fd, &info) != 0) {
        throw std::system_error(errno, std::generic_category(), "fstat " + path);
    }
    if (!S_ISREG(info.st_mode)) {
        throw std::system_error(EINVAL, std::generic_category(), "expected a regular file " + path);
    }
    return info;
}

bool ReadAppendState(int lock, const std::string &lockPath, AppendState &state)
{
    const auto info = ReadRegularFileStat(lock, lockPath);
    const auto stateSize = TEMP_FAILURE_RETRY(pread(lock, &state, sizeof(state), 0));
    if (stateSize < 0) {
        throw std::system_error(errno, std::generic_category(), "pread " + lockPath);
    }
    const bool recover = stateSize == static_cast<ssize_t>(sizeof(state)) &&
                         info.st_size == static_cast<off_t>(sizeof(state));
    if (!recover && stateSize != 0 && (stateSize != 3 || memcmp(&state, "V2\n", 3) != 0)) {
        throw std::system_error(EINVAL, std::generic_category(), "invalid append state " + lockPath);
    }
    return recover;
}

bool MatchesAppendState(const struct stat &info, const AppendState &state)
{
    return state.device == info.st_dev && state.inode == info.st_ino && state.offset >= 0 &&
           state.offset <= info.st_size;
}

bool RestoreAppendOffset(int fd, int lock, off_t offset)
{
    return TEMP_FAILURE_RETRY(ftruncate(fd, offset)) == 0 && TEMP_FAILURE_RETRY(ftruncate(lock, 0)) == 0;
}

void RecoverInterruptedAppend(int fd, int lock, const std::string &active, const AppendState &state, struct stat &info)
{
    if (!MatchesAppendState(info, state)) {
        throw std::system_error(EINVAL, std::generic_category(), "mismatched append state " + active);
    }
    if (!RestoreAppendOffset(fd, lock, state.offset)) {
        throw std::system_error(errno, std::generic_category(), "recover append " + active);
    }
    info.st_size = state.offset;
}

void ValidateKpiFile(int fd, const std::string &active)
{
    constexpr char schema[] = "{\"timeStamp\":";
    char found[sizeof(schema) - 1];
    const auto prefixSize = TEMP_FAILURE_RETRY(pread(fd, found, sizeof(found), 0));
    if (prefixSize < 0) {
        throw std::system_error(errno, std::generic_category(), "pread " + active);
    }
    if (prefixSize != sizeof(found) || memcmp(found, schema, sizeof(found)) != 0) {
        throw std::system_error(EINVAL, std::generic_category(), "invalid KPI format " + active);
    }
}

void RotateStatFile(const std::string &directory, const std::string &prefix, const std::string &active)
{
    const auto history = ReadStatHistory(directory, prefix);
    auto name = StatTime(time(nullptr), "%Y%m%d-%H%M%S");
    if (name.size() != 15) {
        throw std::system_error(EINVAL, std::generic_category(), "format archive timestamp " + active);
    }
    if (!history.empty() && history.rbegin()->first.substr(0, 15) >= name) {
        const auto &last = history.rbegin()->first;
        const auto sequence = std::stoul(last.substr(15)) + 1;
        if (sequence > 999999999) {
            throw std::system_error(EOVERFLOW, std::generic_category(), "archive sequence " + active);
        }
        std::ostringstream numbered;
        numbered.imbue(std::locale::classic());
        numbered << last.substr(0, 15) << '.' << std::setw(9) << std::setfill('0') << sequence;
        name = numbered.str();
    }
    const auto pending = active + '.' + name + ".pending";
    if (rename(active.c_str(), pending.c_str()) != 0) {
        throw std::system_error(errno, std::generic_category(), "rename " + active);
    }
}

bool AppendStatRecord(int &fd, const std::string &active, int lock, const std::string &lockPath,
                      const struct stat &info, const std::string &text, const std::atomic<bool> &running)
{
    // Save the last committed size so the next writer can roll back an interrupted append.
    const AppendState state{info.st_dev, info.st_ino, info.st_size};
    const auto savedSize = TEMP_FAILURE_RETRY(pwrite(lock, &state, sizeof(state), 0));
    if (savedSize != static_cast<ssize_t>(sizeof(state))) {
        const int stateErrno = savedSize < 0 ? errno : EIO;
        TEMP_FAILURE_RETRY(ftruncate(lock, 0));
        throw std::system_error(stateErrno, std::generic_category(), "pwrite " + lockPath);
    }
    size_t offset = 0;
    int writeErrno = 0;
    while (offset < text.size() && running) {
        const auto written = LibcApi::write(fd, text.data() + offset, text.size() - offset);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            writeErrno = written < 0 ? errno : EIO;
            break;
        }
        offset += written;
    }
    const bool closed = LibcApi::close(fd) == 0;
    if (!closed && writeErrno == 0) {
        writeErrno = errno;
    }
    fd = -1;
    if (!closed || offset != text.size()) {
        fd = LibcApi::open(active.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
        struct stat current {};
        if (fd >= 0 && fstat(fd, &current) == 0 && MatchesAppendState(current, state)) {
            RestoreAppendOffset(fd, lock, state.offset);
        }
        if (!running && writeErrno == 0) {
            return false;
        }
        throw std::system_error(writeErrno != 0 ? writeErrno : EIO, std::generic_category(), "append " + active);
    }
    if (TEMP_FAILURE_RETRY(ftruncate(lock, 0)) != 0) {
        throw std::system_error(errno, std::generic_category(), "commit append " + lockPath);
    }
    return true;
}

// The caller holds the archive lock throughout compression and publication.
bool CompressStat(const std::string &source, const std::string &writerPath, const std::atomic<bool> &running)
{
    const auto archive = source.substr(0, source.size() - 8) + ".gz";
    const auto temp = archive + ".tmp";
    RemoveStatFile(temp);
    const int fd = LibcApi::open(temp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0640);
    if (fd < 0) {
        throw std::system_error(errno, std::generic_category(), "open " + temp);
    }
    auto cleanup = MakeScopeExit([&] {
        LibcApi::close(fd);
        unlink(temp.c_str());
    });
    const auto checkSpawn = [&](int error, const char *operation) {
        if (error != 0) {
            throw std::system_error(error, std::generic_category(), std::string(operation) + ' ' + source);
        }
    };
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attrs;
    checkSpawn(posix_spawn_file_actions_init(&actions), "posix_spawn_file_actions_init");
    auto destroyActions = MakeScopeExit([&] { posix_spawn_file_actions_destroy(&actions); });
    checkSpawn(posix_spawnattr_init(&attrs), "posix_spawnattr_init");
    auto destroyAttrs = MakeScopeExit([&] { posix_spawnattr_destroy(&attrs); });
    checkSpawn(posix_spawnattr_setpgroup(&attrs, 0), "posix_spawnattr_setpgroup");
    checkSpawn(posix_spawnattr_setflags(&attrs, POSIX_SPAWN_SETPGROUP), "posix_spawnattr_setflags");
    checkSpawn(posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, source.c_str(), O_RDONLY | O_NOFOLLOW, 0),
               "posix_spawn_file_actions_addopen stdin");
    checkSpawn(posix_spawn_file_actions_adddup2(&actions, fd, STDOUT_FILENO), "posix_spawn_file_actions_adddup2");
    checkSpawn(posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0),
               "posix_spawn_file_actions_addopen stderr");
    char gzip[] = "gzip", option[] = "-c";
    char *argv[] = {gzip, option, nullptr};
    pid_t pid;
    checkSpawn(posix_spawnp(&pid, gzip, &actions, &attrs, argv, ::environ), "posix_spawnp gzip");
    bool reaped = false;
    auto reapChild = MakeScopeExit([&] {
        if (!reaped) {
            kill(-pid, SIGKILL);
            while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        }
    });
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (;;) {
        const auto result = waitpid(pid, &status, WNOHANG);
        if (result == pid) {
            reaped = true;
            break;
        }
        if (result < 0 && errno != EINTR) {
            reaped = errno == ECHILD;
            throw std::system_error(errno, std::generic_category(), "waitpid gzip " + source);
        }
        if (!running) {
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::system_error(ETIMEDOUT, std::generic_category(), "gzip " + source);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        throw std::system_error(EIO, std::generic_category(), "gzip " + source);
    }
    struct stat info {};
    if (fstat(fd, &info) != 0) {
        throw std::system_error(errno, std::generic_category(), "fstat " + temp);
    }
    if (info.st_size <= 0) {
        throw std::system_error(EIO, std::generic_category(), "empty gzip output " + temp);
    }
    if (fchmod(fd, 0440) != 0) {
        throw std::system_error(errno, std::generic_category(), "fchmod " + temp);
    }
    // Serialize publication with rotation so its directory scan sees the pending file or the archive.
    const int writer = OpenStatWriter(writerPath);
    auto closeWriter = MakeScopeExit([&] { LibcApi::close(writer); });
    if (!LockStatWriter(writer, writerPath, running)) {
        return false;
    }
    if (link(temp.c_str(), archive.c_str()) != 0) {
        throw std::system_error(errno, std::generic_category(), "publish " + archive);
    }
    // A published archive is complete. A later cycle can finish removing the pending source.
    RemoveStatFile(source);
    return true;
}
} // namespace

void StatExportWorker::LogFailure(const std::string &error)
{
    const auto now = std::chrono::steady_clock::now();
    if (now >= next_error_log_) {
        next_error_log_ = now + std::chrono::seconds(30);
        UBS_VLOG_ERR("Stat export failed, directory=%s, error=%s. "
                     "The next export cycle will retry. Check permissions, free disk space and gzip availability.",
                     output_dir_.c_str(), error.c_str());
    }
}

void StatExportWorker::OutputStat(const std::string &stem, const char *extension, const std::string &text)
{
    try {
        if (AppendStat(stem, extension, text)) {
            ArchiveStatFiles(stem, extension);
        }
    } catch (const std::exception &e) {
        LogFailure(e.what());
    }
}

bool StatExportWorker::AppendStat(const std::string &stem, const char *extension, const std::string &text)
{
    constexpr off_t limit = 20 * 1024 * 1024;
    const auto prefix = stem + extension;
    const auto active = output_dir_ + '/' + prefix;
    const auto lockPath = output_dir_ + "/." + stem + ".lock";
    const int lock = LibcApi::open(lockPath.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0660);
    if (lock < 0) {
        throw std::system_error(errno, std::generic_category(), "open " + lockPath);
    }
    auto closeLock = MakeScopeExit([&] { LibcApi::close(lock); });
    if (!LockStatWriter(lock, lockPath, running_)) {
        return false;
    }

    AppendState state{};
    const bool recover = ReadAppendState(lock, lockPath, state);
    constexpr int openFlags = O_CREAT | O_RDWR | O_APPEND | O_CLOEXEC | O_NOFOLLOW;
    int fd = LibcApi::open(active.c_str(), openFlags, 0640);
    if (fd < 0) {
        throw std::system_error(errno, std::generic_category(), "open " + active);
    }
    auto closeFile = MakeScopeExit([&] {
        if (fd >= 0) {
            LibcApi::close(fd);
        }
    });
    auto info = ReadRegularFileStat(fd, active);
    if (recover) {
        RecoverInterruptedAppend(fd, lock, active, state, info);
    }
    if (stem == "ubsocket_kpi" && info.st_size != 0) {
        ValidateKpiFile(fd, active);
    }
    if (info.st_size > limit) {
        RotateStatFile(output_dir_, prefix, active);
        LibcApi::close(fd);
        fd = LibcApi::open(active.c_str(), openFlags | O_EXCL, 0640);
        if (fd < 0) {
            throw std::system_error(errno, std::generic_category(), "open " + active);
        }
        info = ReadRegularFileStat(fd, active);
    }

    if (!AppendStatRecord(fd, active, lock, lockPath, info, text, running_)) {
        return false;
    }
    if (info.st_size + text.size() > limit) {
        RotateStatFile(output_dir_, prefix, active);
    }
    return true;
}

void StatExportWorker::ArchiveStatFiles(const std::string &stem, const char *extension)
{
    constexpr size_t maxArchives = 3;
    const auto lockPath = output_dir_ + "/." + stem + ".archive.lock";
    const int lock = LibcApi::open(lockPath.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0660);
    if (lock < 0) {
        throw std::system_error(errno, std::generic_category(), "open " + lockPath);
    }
    auto closeLock = MakeScopeExit([&] { LibcApi::close(lock); });
    if (TEMP_FAILURE_RETRY(flock(lock, LOCK_EX | LOCK_NB)) != 0) {
        if (errno == EWOULDBLOCK) {
            return;
        }
        throw std::system_error(errno, std::generic_category(), "flock " + lockPath);
    }
    const auto writerPath = output_dir_ + "/." + stem + ".lock";
    auto history = ReadStatHistory(output_dir_, stem + extension);
    for (auto item = history.begin(); item != history.end();) {
        try {
            RemoveStatFile(item->second + ".gz.tmp");
            const bool pending = StatFileExists(item->second + ".pending");
            const bool compressed = StatFileExists(item->second + ".gz");
            if (compressed && pending) {
                RemoveStatFile(item->second + ".pending");
            }
            if (!pending && !compressed) {
                item = history.erase(item);
                continue;
            }
        } catch (const std::exception &e) {
            LogFailure(e.what());
        }
        ++item;
    }
    const size_t expired = history.size() > maxArchives ? history.size() - maxArchives : 0;
    size_t index = 0;
    for (const auto &item : history) {
        if (!running_) {
            return;
        }
        try {
            if (index++ < expired) {
                RemoveStatArchive(item.second);
            } else if (StatFileExists(item.second + ".pending") &&
                       !CompressStat(item.second + ".pending", writerPath, running_)) {
                return;
            }
        } catch (const std::exception &e) {
            LogFailure(e.what());
        }
    }
    // Include rotations completed by other writers while gzip was running.
    const int writer = OpenStatWriter(writerPath);
    auto closeWriter = MakeScopeExit([&] { LibcApi::close(writer); });
    if (!LockStatWriter(writer, writerPath, running_)) {
        return;
    }
    history = ReadStatHistory(output_dir_, stem + extension);
    size_t remaining = history.size();
    for (const auto &item : history) {
        if (remaining <= maxArchives) {
            break;
        }
        RemoveStatArchive(item.second);
        RemoveStatFile(item.second + ".gz.tmp");
        --remaining;
    }
    // Release the archive lock first so the next writer can always schedule maintenance.
    if (flock(lock, LOCK_UN) != 0) {
        throw std::system_error(errno, std::generic_category(), "unlock " + lockPath);
    }
}

} // namespace ubs
} // namespace ock
