#include <Geode/Geode.hpp>
#include <Geode/modify/SupportLayer.hpp>

#include "Geode/cocos/menu_nodes/CCMenu.h"
#include "Geode/ui/Button.hpp"
#include "Geode/ui/Notification.hpp"
#include "LevelStatsManager.hpp"

using namespace geode::prelude;

class $modify(LeaderboardTools, SupportLayer) {
    void customSetup() {
        SupportLayer::customSetup();

        auto layer = m_mainLayer;

        auto buttonMenu = CCMenu::create();
        layer->addChild(buttonMenu);
        buttonMenu->setPosition(layer->getContentSize() * 0.5f + CCPoint{98.f, -90.f});

        auto spr = CCScale9Sprite::create("GJ_button_04.png");
        spr->setContentSize({41.5f, 25.f});

        auto label = CCLabelBMFont::create("File", "bigFont.fnt");
        label->setScale(0.4f);
        label->setPosition(spr->getContentSize() * 0.5f + CCPoint{0.f, 1.f});
        spr->addChild(label, 1);

        auto fileExtractButton = geode::Button::createWithNode(
            spr,
            [](auto*) {
                LevelStatsManager::extractLevels([](auto result) {
                    if (result.isErr()) {
                        FLAlertLayer::create("Export failed", result.unwrapErr(), "OK")->show();
                        return;
                    }

                    if (!result.unwrap()) return;

                    Notification::create("Success! Level Stats File exported.", NotificationIcon::Success)->show();
                });
            }
        );

        buttonMenu->addChild(fileExtractButton);
    }
};
