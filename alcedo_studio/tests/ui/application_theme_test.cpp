//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <QColor>
#include <QCoreApplication>
#include <QFile>
#include <QProcess>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QVariantMap>
#include <array>
#include <cmath>

#include "ui/alcedo_main/app_theme.hpp"

namespace {
using alcedo::ui::AppTheme;

constexpr auto kPreference = "ui/theme";

void           UseSettingsDirectory(const QString& directory) {
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, directory);
  QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, directory + "/system");
}

void ExpectThemeAtStartup(const QString& directory, int index) {
  QProcess child;
  child.start(QCoreApplication::applicationFilePath(),
              {QStringLiteral("--read-theme"), directory, QString::number(index)});
  ASSERT_TRUE(child.waitForFinished());
  EXPECT_EQ(child.exitStatus(), QProcess::NormalExit);
  EXPECT_EQ(child.exitCode(), 0);
}

auto Contrast(QColor a, QColor b) -> double {
  const auto luminance = [](double channel) {
    return channel <= 0.04045 ? channel / 12.92 : std::pow((channel + 0.055) / 1.055, 2.4);
  };
  // The approved foregrounds and backgrounds are equal-channel neutrals.
  const auto first  = luminance(a.redF());
  const auto second = luminance(b.redF());
  return first > second ? (first + 0.05) / (second + 0.05) : (second + 0.05) / (first + 0.05);
}

TEST(ApplicationTheme, DarkGrayStartsWhenThereIsNoRecognizedPreference) {
  QTemporaryDir directory;
  ASSERT_TRUE(directory.isValid());
  UseSettingsDirectory(directory.path());
  ExpectThemeAtStartup(directory.path(), 3);

  QSettings settings;
  settings.setValue(QLatin1String(kPreference), QStringLiteral("unsupported-theme"));
  settings.sync();
  ASSERT_EQ(settings.status(), QSettings::NoError);
  ExpectThemeAtStartup(directory.path(), 3);
}

TEST(ApplicationTheme, FiveChoicesUseApprovedSurroundAndSoftenedTextColors) {
  auto&      theme   = AppTheme::Instance();
  const auto choices = theme.availableThemes();
  ASSERT_EQ(choices.size(), 5);
  constexpr std::array names{"White", "Light Gray", "Medium Gray", "Dark Gray", "Darker Gray"};
  constexpr std::array surrounds{0xFEFEFE, 0xD2D2D2, 0x808080, 0x404040, 0x272727};
  constexpr std::array primary{0x303030, 0x2D2D2D, 0x151515, 0xD2D2D2, 0xC8C8C8};
  constexpr std::array secondary{0x5C5C5C, 0x4A4A4A, 0x292929, 0xB8B8B8, 0xAAAAAA};
  const int            original = theme.currentThemeIndex();
  for (int index = 0; index < choices.size(); ++index) {
    const auto row = choices[index].toMap();
    EXPECT_EQ(row.value(QStringLiteral("index")).toInt(), index);
    EXPECT_EQ(row.value(QStringLiteral("label")).toString(), QLatin1String(names[index]));
    theme.setCurrentThemeIndex(index);
    EXPECT_EQ(theme.bgCanvasColor(), QColor::fromRgb(surrounds[index]));
    EXPECT_EQ(theme.textColor(), QColor::fromRgb(primary[index]));
    EXPECT_EQ(theme.iconColor(), theme.textColor());
    EXPECT_EQ(theme.textMutedColor(), QColor::fromRgb(secondary[index]));
    const auto selection_ink = theme.editorListSelectedInkColor();
    EXPECT_NE(selection_ink, QColor(Qt::white));
    EXPECT_NE(selection_ink, QColor(Qt::black));
    EXPECT_GE(Contrast(theme.textColor(), theme.bgCanvasColor()), 4.5);
    EXPECT_GE(Contrast(theme.textColor(), theme.filmstripColor()), 4.5);
    EXPECT_GE(Contrast(theme.textMutedColor(), theme.adjustmentBodyColor()), 4.5);
    EXPECT_GE(Contrast(selection_ink, theme.editorListSelectedFillColor()), 4.5);
    EXPECT_GE(Contrast(theme.activeThumbnailTextColor(), theme.activeThumbnailColor()), 4.5);
    EXPECT_GE(Contrast(theme.focusOutlineColor(), theme.controlFillColor()), 3.0);
  }
  theme.setCurrentThemeIndex(3);
  EXPECT_EQ(theme.toolbarColor(), QColor(0x11, 0x11, 0x11));
  EXPECT_EQ(theme.bgPanelColor(), QColor(0x29, 0x29, 0x29));
  EXPECT_EQ(theme.adjustmentBodyColor(), QColor(0x47, 0x47, 0x47));
  EXPECT_EQ(theme.filmstripColor(), QColor(0x57, 0x57, 0x57));
  EXPECT_EQ(theme.activeThumbnailColor(), QColor(0xBF, 0xBF, 0xBF));
  theme.setCurrentThemeIndex(original);
}

TEST(ApplicationTheme, ApplyingThemePublishesLiveAndRestoresItInANewProcess) {
  QTemporaryDir directory;
  ASSERT_TRUE(directory.isValid());
  UseSettingsDirectory(directory.path());
  auto& theme = AppTheme::Instance();
  theme.setCurrentThemeIndex(3);
  const QSignalSpy changed(&theme, &AppTheme::ThemeChanged);

  ASSERT_TRUE(theme.applyTheme(4));
  EXPECT_EQ(theme.currentThemeIndex(), 4);
  EXPECT_EQ(theme.bgCanvasColor(), QColor(0x27, 0x27, 0x27));
  EXPECT_EQ(changed.size(), 1);
  EXPECT_EQ(QSettings{}.value(QLatin1String(kPreference)).toString(),
            QStringLiteral("darker-gray"));
  ExpectThemeAtStartup(directory.path(), 4);

  EXPECT_FALSE(theme.applyTheme(-1));
  EXPECT_FALSE(theme.applyTheme(5));
  EXPECT_TRUE(theme.applyTheme(4));
  EXPECT_EQ(changed.size(), 1);
  EXPECT_EQ(theme.currentThemeIndex(), 4);
  ExpectThemeAtStartup(directory.path(), 4);
}

TEST(ApplicationTheme, PreferenceWriteFailureKeepsTheActivePalette) {
  QTemporaryDir directory;
  ASSERT_TRUE(directory.isValid());
  QFile blocked(directory.filePath("file-in-place-of-settings-directory"));
  ASSERT_TRUE(blocked.open(QIODevice::WriteOnly));
  blocked.close();
  UseSettingsDirectory(blocked.fileName());
  auto& theme = AppTheme::Instance();
  theme.setCurrentThemeIndex(3);
  const QSignalSpy changed(&theme, &AppTheme::ThemeChanged);
  EXPECT_FALSE(theme.applyTheme(0));
  EXPECT_EQ(theme.currentThemeIndex(), 3);
  EXPECT_EQ(changed.size(), 0);
}
}  // namespace

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  QCoreApplication::setOrganizationName(QStringLiteral("AlcedoThemeTest"));
  QCoreApplication::setApplicationName(QStringLiteral("Preferences"));
  const auto arguments = app.arguments();
  if (arguments.size() == 4 && arguments[1] == QStringLiteral("--read-theme")) {
    UseSettingsDirectory(arguments[2]);
    return AppTheme::Instance().currentThemeIndex() == arguments[3].toInt() ? 0 : 1;
  }

  QTemporaryDir initial_settings;
  if (!initial_settings.isValid()) {
    return 1;
  }
  UseSettingsDirectory(initial_settings.path());
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
