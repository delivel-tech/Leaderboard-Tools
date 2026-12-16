#pragma once

#include <Geode/utils/file.hpp>
#include <Geode/utils/function.hpp>

class GJGameLevel;

class LevelStatsManager final {
public:
    using Completion = geode::Function<void(geode::utils::file::PickResult)>;
    static void extractLevels(Completion completion = {});

    [[nodiscard]] static geode::Result<> uncompleteLevel();
    [[nodiscard]] static geode::Result<> uncompleteLevel(GJGameLevel* level);
};
