#include <gtest/gtest.h>
#include "core/ha_units.h"
#include "core/types.h"

TEST(HaModelIndex, KnownModels)
{
    EXPECT_EQ(ha_model_index(WATERIUS_MODEL_1), 0);
    EXPECT_EQ(ha_model_index(1), 1); // 4C2W
    EXPECT_EQ(ha_model_index(WATERIUS_MODEL_2), 2);
}

TEST(HaModelIndex, ThisFirmwareModelIsKnown)
{
    // Сборка под модель, которой нет в таблице, показала бы в HA "Unknown"
    EXPECT_NE(ha_model_index(WATERIUS_MODEL), HA_MODEL_UNKNOWN) << "WATERIUS_MODEL=" << WATERIUS_MODEL;
}

TEST(HaModelIndex, NeverPastTheTable)
{
    // Модель приходит от attiny: новая плата или битый байт не должны читать память за таблицей
    for (int model = 0; model <= 255; model++)
    {
        EXPECT_LT(ha_model_index((uint8_t)model), HA_MODEL_COUNT) << "model=" << model;
    }
    EXPECT_EQ(ha_model_index(3), HA_MODEL_UNKNOWN);
    EXPECT_EQ(ha_model_index(255), HA_MODEL_UNKNOWN);
}
