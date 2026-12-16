#include "Geode/ui/Button.hpp"
#include <Geode/Geode.hpp>
#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/modify/GameLevelOptionsLayer.hpp>

#include "Geode/ui/Notification.hpp"
#include "LevelStatsManager.hpp"

using namespace geode::prelude;

class $modify(UncompletingLevel, GameLevelOptionsLayer) {
    void setupOptions() override {
        GameLevelOptionsLayer::setupOptions();
        if (!m_level || m_buttonMenu->getChildByID("uncomplete-button"_spr)) return;

        auto spr = ButtonSprite::create("Uncomplete", "bigFont.fnt", "GJ_button_06.png");
        spr->setScale(0.55f);

        auto uncompleteButton = geode::Button::createWithNode(
            spr,
            [this](auto*) {
                createQuickPopup(
                    "Are you sure?",
                    "Confirm that you want to uncomplete this level",
                    "Cancel", "Confirm",
                    [this](auto, bool confirm) {
                        if (confirm) {
                            auto result = LevelStatsManager::uncompleteLevel(m_level);

                            if (result.isErr()) {
                                Notification::create("Failed to uncomplete!", NotificationIcon::Error)->show();
                                return;
                            }

                            Notification::create("Success! Uncompleted.", NotificationIcon::Success)->show();
                        }
                    }
                );
            }
        );

        uncompleteButton->setID("uncomplete-button"_spr);
        m_buttonMenu->addChild(uncompleteButton);
        uncompleteButton->setPosition(-120, -110);
    }
};
