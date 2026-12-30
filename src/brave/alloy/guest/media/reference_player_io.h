// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PLAYER_IO_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PLAYER_IO_H_

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace alloy::reference {

// The new directory of one recording, held from its making to the last file. What
// is put at its path meanwhile gets nothing: every name is looked up in here, and
// no file is taken over or reached through a link.
class OutputDirectory {
 public:
  // Where a program that Spawn() starts finds this directory.
  static constexpr char kInChild[] = "/proc/self/fd/3";

  OutputDirectory() = default;
  OutputDirectory(const OutputDirectory&) = delete;
  OutputDirectory& operator=(const OutputDirectory&) = delete;
  ~OutputDirectory() { if (fd_ >= 0) close(fd_); }

  // False for a path that exists.
  bool Make(std::filesystem::path path) {
    if (fd_ >= 0) return false;
    if (!path.has_filename()) path = path.parent_path();
    const auto above = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    std::error_code error;
    std::filesystem::create_directories(above, error);
    if (error) return false;
    const int parent = open(above.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (parent < 0) return false;
    const auto name = path.filename();
    int made = -1;
    if (mkdirat(parent, name.c_str(), 0777) == 0)
      made = openat(parent, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(parent);
    if (made < 0) return false;
    // Above the numbers that a child gets.
    fd_ = fcntl(made, F_DUPFD_CLOEXEC, 10);
    close(made);
    return fd_ >= 0;
  }

  // A new file for writing, or -1.
  int Create(const std::string& name) const {
    return openat(fd_, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
  }
  bool Open(std::ofstream& stream, const std::string& name, std::ios::openmode mode = std::ios::out) const {
    const int file = Create(name);
    if (file < 0) { stream.setstate(std::ios::failbit); return false; }
    stream.open("/proc/self/fd/" + std::to_string(file), mode);
    close(file);
    return stream.is_open();
  }
  bool Write(const std::string& name, const std::string& text) const {
    std::ofstream stream;
    if (!Open(stream, name)) return false;
    stream << text;
    stream.close();
    return static_cast<bool>(stream);
  }
  bool Rename(const std::string& from, const std::string& to) const {
    return syscall(SYS_renameat2, fd_, from.c_str(), fd_, to.c_str(), RENAME_NOREPLACE) == 0;
  }
  bool Remove(const std::string& name) const { return unlinkat(fd_, name.c_str(), 0) == 0; }

  // Starts a program that writes to |log| in here, and finds the rest at kInChild.
  pid_t Spawn(std::vector<std::string> args, int input, const std::string& log) const {
    const int fd = Create(log);
    if (fd < 0) return -1;
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, fd, STDERR_FILENO);
    posix_spawn_file_actions_adddup2(&actions, fd, STDOUT_FILENO);
    if (input >= 0) posix_spawn_file_actions_adddup2(&actions, input, STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, fd_, 3);
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    pid_t pid = -1;
    const int error = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions); close(fd);
    return error ? -1 : pid;
  }

 private:
  int fd_ = -1;
};

inline bool Wait(pid_t pid) {
  int status = 0;
  if (pid < 0) return false;
  while (waitpid(pid, &status, 0) < 0) { if (errno != EINTR) return false; }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

inline bool ClosePlaybackEvidence(std::ofstream& evidence) {
  evidence.close();
  return static_cast<bool>(evidence);
}
}  // namespace alloy::reference

#endif
