#include "RecipeStore.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {

constexpr const char* kRecipeDirectory = "/recipes";
constexpr const char* kRecipeSuffix = ".crr";
constexpr const char* kTemporarySuffix = ".tmp";
constexpr const char* kBackupSuffix = ".bak";

const char* baseName(const char* path) {
  if (path == nullptr) return nullptr;
  const char* slash = std::strrchr(path, '/');
  return slash == nullptr ? path : slash + 1;
}

bool endsWith(const char* value, const char* suffix) {
  if (value == nullptr || suffix == nullptr) return false;
  const std::size_t valueLength = std::strlen(value);
  const std::size_t suffixLength = std::strlen(suffix);
  return valueLength >= suffixLength &&
         std::memcmp(value + valueLength - suffixLength, suffix, suffixLength) == 0;
}

}  // namespace

bool RecipeStore::validId(const char* id) {
  return coffeeroast::validControlIdentifier(id, kRecipeIdCapacity);
}

bool RecipeStore::pathFor(const char* id, const char* suffix, char* path,
                          std::size_t capacity) {
  if (!validId(id) || suffix == nullptr || path == nullptr || capacity == 0U) return false;
  const int written = std::snprintf(path, capacity, "%s/%s%s", kRecipeDirectory, id, suffix);
  return written > 0 && static_cast<std::size_t>(written) < capacity;
}

bool RecipeStore::decodeFile(const char* path, coffeeroast::Recipe& recipe) {
  recipe = {};
  File file = LittleFS.open(path, FILE_READ);
  if (!file) return false;
  const std::size_t size = file.size();
  if (size == 0U || size > coffeeroast::kRecipeRecordCapacity) {
    file.close();
    return false;
  }
  recordScratchA_.fill(0U);
  const bool read = file.read(recordScratchA_.data(), size) == size;
  file.close();
  return read && coffeeroast::decodeRecipeRecord(recordScratchA_.data(), size, recipe);
}

bool RecipeStore::recordsEqual(const coffeeroast::Recipe& left,
                               const coffeeroast::Recipe& right) {
  recordScratchA_.fill(0U);
  recordScratchB_.fill(0U);
  std::size_t leftSize = 0U;
  std::size_t rightSize = 0U;
  return coffeeroast::encodeRecipeRecord(left, recordScratchA_, leftSize) &&
         coffeeroast::encodeRecipeRecord(right, recordScratchB_, rightSize) &&
         leftSize == rightSize &&
         std::memcmp(recordScratchA_.data(), recordScratchB_.data(), leftSize) == 0;
}

void RecipeStore::setHealthy(bool healthy) {
  portENTER_CRITICAL(&summaryMux_);
  healthy_ = healthy;
  portEXIT_CRITICAL(&summaryMux_);
}

bool RecipeStore::healthy() const {
  portENTER_CRITICAL(&summaryMux_);
  const bool copy = healthy_;
  portEXIT_CRITICAL(&summaryMux_);
  return copy;
}

bool RecipeStore::recoverArtifactsLocked() {
  artifactIds_.fill({});
  std::size_t count = 0U;
  File directory = LittleFS.open(kRecipeDirectory);
  if (!directory || !directory.isDirectory()) return false;
  File file = directory.openNextFile();
  while (file) {
    const char* name = baseName(file.name());
    const bool artifact = endsWith(name, kTemporarySuffix) || endsWith(name, kBackupSuffix);
    if (artifact) {
      const std::size_t suffixLength = 4U;
      const std::size_t nameLength = std::strlen(name);
      const std::size_t idLength = nameLength - suffixLength;
      if (idLength == 0U || idLength >= kRecipeIdCapacity || count >= artifactIds_.size()) {
        file.close();
        directory.close();
        return false;
      }
      std::memcpy(artifactIds_[count].data(), name, idLength);
      if (!validId(artifactIds_[count].data())) {
        file.close();
        directory.close();
        return false;
      }
      bool duplicate = false;
      for (std::size_t index = 0U; index < count; ++index) {
        duplicate = duplicate ||
                    std::strcmp(artifactIds_[index].data(), artifactIds_[count].data()) == 0;
      }
      if (!duplicate) ++count;
    }
    file.close();
    file = directory.openNextFile();
  }
  directory.close();

  for (std::size_t index = 0U; index < count; ++index) {
    char target[64]{};
    char temporary[64]{};
    char backup[64]{};
    if (!pathFor(artifactIds_[index].data(), kRecipeSuffix, target, sizeof(target)) ||
        !pathFor(artifactIds_[index].data(), kTemporarySuffix, temporary, sizeof(temporary)) ||
        !pathFor(artifactIds_[index].data(), kBackupSuffix, backup, sizeof(backup))) {
      return false;
    }
    const bool targetExists = LittleFS.exists(target);
    if (targetExists && decodeFile(target, recipeScratch_)) {
      if (LittleFS.exists(temporary) && !LittleFS.remove(temporary)) return false;
      if (LittleFS.exists(backup) && !LittleFS.remove(backup)) return false;
      continue;
    }

    const bool temporaryExists = LittleFS.exists(temporary);
    const bool temporaryValid = temporaryExists && decodeFile(temporary, recipeScratch_);
    const bool backupExists = LittleFS.exists(backup);
    const bool backupValid = backupExists && decodeFile(backup, recipeScratch_);
    const char* recoverySource = temporaryValid ? temporary : (backupValid ? backup : nullptr);
    if (recoverySource == nullptr) return false;
    if (targetExists && !LittleFS.remove(target)) return false;
    if (!LittleFS.rename(recoverySource, target)) return false;
    if (!decodeFile(target, recipeScratch_)) return false;
    if (temporaryExists && std::strcmp(recoverySource, temporary) != 0 &&
        LittleFS.exists(temporary) && !LittleFS.remove(temporary)) {
      return false;
    }
    if (backupExists && std::strcmp(recoverySource, backup) != 0 &&
        LittleFS.exists(backup) && !LittleFS.remove(backup)) {
      return false;
    }
  }
  return true;
}

bool RecipeStore::refreshLocked() {
  std::array<StoredRecipeSummary, kMaximumStoredRecipes> refreshed{};
  std::size_t count = 0U;
  File directory = LittleFS.open(kRecipeDirectory);
  if (!directory || !directory.isDirectory()) return false;
  File file = directory.openNextFile();
  while (file) {
    const char* name = baseName(file.name());
    if (endsWith(name, kRecipeSuffix)) {
      const std::size_t nameLength = std::strlen(name);
      const std::size_t idLength = nameLength - std::strlen(kRecipeSuffix);
      if (idLength == 0U || idLength >= kRecipeIdCapacity || count >= refreshed.size()) {
        file.close();
        directory.close();
        return false;
      }
      std::memcpy(refreshed[count].id.data(), name, idLength);
      if (!validId(refreshed[count].id.data())) {
        file.close();
        directory.close();
        return false;
      }
      char path[64]{};
      if (!pathFor(refreshed[count].id.data(), kRecipeSuffix, path, sizeof(path)) ||
          !decodeFile(path, recipeScratch_)) {
        file.close();
        directory.close();
        return false;
      }
      refreshed[count].revision = recipeScratch_.revision;
      refreshed[count].pointCount = static_cast<std::uint16_t>(recipeScratch_.pointCount);
      refreshed[count].durationMs = recipeScratch_.points[recipeScratch_.pointCount - 1U].timeMs;
      ++count;
    }
    file.close();
    file = directory.openNextFile();
  }
  directory.close();
  for (std::size_t index = 1U; index < count; ++index) {
    StoredRecipeSummary value = refreshed[index];
    std::size_t position = index;
    while (position > 0U &&
           std::strcmp(refreshed[position - 1U].id.data(), value.id.data()) > 0) {
      refreshed[position] = refreshed[position - 1U];
      --position;
    }
    refreshed[position] = value;
  }
  portENTER_CRITICAL(&summaryMux_);
  summaries_ = refreshed;
  summaryCount_ = count;
  portEXIT_CRITICAL(&summaryMux_);
  return true;
}

bool RecipeStore::begin() {
  if (!storage_.lockStorage()) {
    setHealthy(false);
    return false;
  }
  const bool ready = (LittleFS.exists(kRecipeDirectory) || LittleFS.mkdir(kRecipeDirectory)) &&
                     recoverArtifactsLocked() && refreshLocked();
  storage_.unlockStorage();
  setHealthy(ready);
  return ready;
}

RecipeStoreResult RecipeStore::upsert(const char* id, const coffeeroast::Recipe& recipe) {
  if (!validId(id)) return RecipeStoreResult::InvalidId;
  if (coffeeroast::validateRecipe(recipe) != coffeeroast::RecipeError::None) {
    return RecipeStoreResult::InvalidRecipe;
  }
  if (!storage_.lockStorage()) return RecipeStoreResult::StorageUnavailable;
  RecipeStoreResult result = RecipeStoreResult::StorageUnavailable;
  do {
    char target[64]{};
    char temporary[64]{};
    char backup[64]{};
    if (!pathFor(id, kRecipeSuffix, target, sizeof(target)) ||
        !pathFor(id, kTemporarySuffix, temporary, sizeof(temporary)) ||
        !pathFor(id, kBackupSuffix, backup, sizeof(backup))) {
      result = RecipeStoreResult::InvalidId;
      break;
    }
    if (!LittleFS.exists(target)) {
      std::array<StoredRecipeSummary, kMaximumStoredRecipes> current{};
      if (list(current) >= current.size()) {
        result = RecipeStoreResult::Full;
        break;
      }
    }
    std::size_t recordSize = 0U;
    if (!coffeeroast::encodeRecipeRecord(recipe, recordScratchA_, recordSize)) {
      result = RecipeStoreResult::InvalidRecipe;
      break;
    }
    if (LittleFS.exists(temporary)) (void)LittleFS.remove(temporary);
    File file = LittleFS.open(temporary, FILE_WRITE);
    if (!file) break;
    const bool written = file.write(recordScratchA_.data(), recordSize) == recordSize;
    file.flush();
    file.close();
    if (!written || !decodeFile(temporary, recipeScratch_) ||
        !recordsEqual(recipe, recipeScratch_)) {
      (void)LittleFS.remove(temporary);
      result = RecipeStoreResult::Corrupt;
      break;
    }
    const bool replacing = LittleFS.exists(target);
    if (LittleFS.exists(backup) && !LittleFS.remove(backup)) break;
    if (replacing && !LittleFS.rename(target, backup)) break;
    if (!LittleFS.rename(temporary, target)) {
      if (replacing) (void)LittleFS.rename(backup, target);
      break;
    }
    if (!decodeFile(target, recipeScratch_) || !recordsEqual(recipe, recipeScratch_)) {
      (void)LittleFS.remove(target);
      if (replacing) (void)LittleFS.rename(backup, target);
      result = RecipeStoreResult::Corrupt;
      break;
    }
    if (!refreshLocked()) {
      const bool newRemoved = LittleFS.remove(target);
      const bool oldRestored = !replacing || LittleFS.rename(backup, target);
      const bool rollbackIndexed = newRemoved && oldRestored && refreshLocked();
      result = rollbackIndexed ? RecipeStoreResult::Corrupt
                               : RecipeStoreResult::StorageUnavailable;
      break;
    }
    if (LittleFS.exists(backup)) (void)LittleFS.remove(backup);
    result = RecipeStoreResult::Ok;
  } while (false);
  storage_.unlockStorage();
  if (result == RecipeStoreResult::Ok) setHealthy(true);
  if (result == RecipeStoreResult::StorageUnavailable || result == RecipeStoreResult::Corrupt) {
    setHealthy(false);
  }
  return result;
}

RecipeStoreResult RecipeStore::get(const char* id, coffeeroast::Recipe& recipe) {
  recipe = {};
  if (!validId(id)) return RecipeStoreResult::InvalidId;
  if (!storage_.lockStorage()) return RecipeStoreResult::StorageUnavailable;
  char path[64]{};
  RecipeStoreResult result = RecipeStoreResult::StorageUnavailable;
  if (!pathFor(id, kRecipeSuffix, path, sizeof(path))) {
    result = RecipeStoreResult::InvalidId;
  } else if (!LittleFS.exists(path)) {
    result = RecipeStoreResult::NotFound;
  } else {
    result = decodeFile(path, recipe) ? RecipeStoreResult::Ok : RecipeStoreResult::Corrupt;
  }
  storage_.unlockStorage();
  if (result == RecipeStoreResult::Corrupt) setHealthy(false);
  return result;
}

RecipeStoreResult RecipeStore::erase(const char* id) {
  if (!validId(id)) return RecipeStoreResult::InvalidId;
  if (!storage_.lockStorage()) return RecipeStoreResult::StorageUnavailable;
  char path[64]{};
  RecipeStoreResult result = RecipeStoreResult::StorageUnavailable;
  if (!pathFor(id, kRecipeSuffix, path, sizeof(path))) {
    result = RecipeStoreResult::InvalidId;
  } else if (!LittleFS.exists(path)) {
    result = RecipeStoreResult::NotFound;
  } else if (LittleFS.remove(path) && refreshLocked()) {
    result = RecipeStoreResult::Ok;
  }
  storage_.unlockStorage();
  if (result == RecipeStoreResult::Ok) setHealthy(true);
  if (result == RecipeStoreResult::StorageUnavailable) setHealthy(false);
  return result;
}

std::size_t RecipeStore::list(
    std::array<StoredRecipeSummary, kMaximumStoredRecipes>& summaries) const {
  portENTER_CRITICAL(&summaryMux_);
  summaries = summaries_;
  const std::size_t count = summaryCount_;
  portEXIT_CRITICAL(&summaryMux_);
  return count;
}

bool RecipeStore::summary(const char* id, StoredRecipeSummary& result) const {
  if (!validId(id)) return false;
  bool found = false;
  portENTER_CRITICAL(&summaryMux_);
  for (std::size_t index = 0U; index < summaryCount_; ++index) {
    if (std::strcmp(summaries_[index].id.data(), id) == 0) {
      result = summaries_[index];
      found = true;
      break;
    }
  }
  portEXIT_CRITICAL(&summaryMux_);
  return found;
}

RecipeStoreResult RecipeStore::findMatching(const coffeeroast::Recipe& recipe,
                                             std::array<char, kRecipeIdCapacity>& id) {
  id.fill('\0');
  std::array<StoredRecipeSummary, kMaximumStoredRecipes> summaries{};
  const std::size_t count = list(summaries);
  if (!storage_.lockStorage()) return RecipeStoreResult::StorageUnavailable;
  RecipeStoreResult result = RecipeStoreResult::NotFound;
  for (std::size_t index = 0U; index < count; ++index) {
    char path[64]{};
    if (!pathFor(summaries[index].id.data(), kRecipeSuffix, path, sizeof(path))) {
      result = RecipeStoreResult::InvalidId;
      break;
    }
    if (!LittleFS.exists(path)) {
      result = RecipeStoreResult::NotFound;
      break;
    }
    if (!decodeFile(path, recipeScratch_)) {
      result = RecipeStoreResult::Corrupt;
      break;
    }
    if (recordsEqual(recipe, recipeScratch_)) {
      id = summaries[index].id;
      result = RecipeStoreResult::Ok;
      break;
    }
  }
  storage_.unlockStorage();
  if (result == RecipeStoreResult::Corrupt) setHealthy(false);
  return result;
}
