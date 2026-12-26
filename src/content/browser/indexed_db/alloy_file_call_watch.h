// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CONTENT_BROWSER_INDEXED_DB_ALLOY_FILE_CALL_WATCH_H_
#define CONTENT_BROWSER_INDEXED_DB_ALLOY_FILE_CALL_WATCH_H_

#include <string>
#include <vector>

#include "base/files/file_path.h"

namespace content::indexed_db {

// Records every file name this program gives to the operating system, on any
// thread, that does not lie in `allowed`. Works at the C library boundary, so it
// also sees base::, SQLite's own files and third-party code. System directories
// such as /proc and /dev are left out.
class AlloyFileCallWatch {
 public:
  explicit AlloyFileCallWatch(const base::FilePath& allowed);
  AlloyFileCallWatch(const AlloyFileCallWatch&) = delete;
  AlloyFileCallWatch& operator=(const AlloyFileCallWatch&) = delete;
  ~AlloyFileCallWatch();

  // "<call> <path>" for each call so far.
  std::vector<std::string> Take();
  // Calls inside the allowed directory, to prove that the watch sees real work.
  size_t allowed_calls() const;
};

}  // namespace content::indexed_db
#endif  // CONTENT_BROWSER_INDEXED_DB_ALLOY_FILE_CALL_WATCH_H_
