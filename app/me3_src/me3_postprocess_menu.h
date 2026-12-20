#pragma once
#include "me3_postprocess_settings.h"
namespace rex { class Runtime; }
namespace me3::postprocess {
bool MenuEnabled();
void LoadMenuChoices(rex::Runtime* runtime);
Choices CurrentMenuChoices();
void SetMenuChoice(int slot,int choice);
void ResetMenuChoices(uint8_t mask);
}
