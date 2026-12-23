#pragma once

#include <Arduino.h>
#include <LittleFS.h>
#include <CoffeeRoastStandaloneCore.h>

#include <array>
#include <cstddef>
#include <cstdint>

#include "RoastLogStore.h"

constexpr std::size_t kRecipeIdCapacity = 33U;
constexpr std::size_t kMaximumStoredRecipes = 32U;

struct StoredRecipeSummary {
  std::array<char, kRecipeIdCapacity> id{};
  std::uint32_t revision{0U};
  std::uint32_t durationMs{0U};
  std::uint16_t pointCount{0U};
};

enum class RecipeStoreResult : std::uint8_t {
  Ok,
  InvalidId,
  InvalidRecipe,
  NotFound,
  Full,
  Busy,
  ActiveConflict,
  BuiltInImmutable,
  StorageUnavailable,
  Corrupt,
};

class RecipeStore {
 public:
  explicit RecipeStore(RoastLogStore& storage) : storage_(storage) {}

  bool begin();
  bool healthy() const;
  RecipeStoreResult upsert(const char* id, const coffeeroast::Recipe& recipe);
  RecipeStoreResult get(const char* id, coffeeroast::Recipe& recipe);
  RecipeStoreResult erase(const char* id);
  std::size_t list(std::array<StoredRecipeSummary, kMaximumStoredRecipes>& summaries) const;
  bool summary(const char* id, StoredRecipeSummary& result) const;
  RecipeStoreResult findMatching(const coffeeroast::Recipe& recipe,
                                 std::array<char, kRecipeIdCapacity>& id);

 private:
  static bool validId(const char* id);
  static bool pathFor(const char* id, const char* suffix, char* path, std::size_t capacity);
  bool decodeFile(const char* path, coffeeroast::Recipe& recipe);
  bool recordsEqual(const coffeeroast::Recipe& left, const coffeeroast::Recipe& right);
  bool recoverArtifactsLocked();
  bool refreshLocked();
  void setHealthy(bool healthy);

  RoastLogStore& storage_;
  mutable portMUX_TYPE summaryMux_ = portMUX_INITIALIZER_UNLOCKED;
  std::array<StoredRecipeSummary, kMaximumStoredRecipes> summaries_{};
  // Recipe records and recovery candidates are too large for Arduino's loopTask
  // stack. All callers hold the shared storage mutex while using this scratch.
  std::array<std::array<char, kRecipeIdCapacity>, kMaximumStoredRecipes * 2U> artifactIds_{};
  coffeeroast::Recipe recipeScratch_{};
  std::array<std::uint8_t, coffeeroast::kRecipeRecordCapacity> recordScratchA_{};
  std::array<std::uint8_t, coffeeroast::kRecipeRecordCapacity> recordScratchB_{};
  std::size_t summaryCount_{0U};
  bool healthy_{false};
};
