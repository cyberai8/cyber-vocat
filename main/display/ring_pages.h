#pragma once

class Application;

namespace vocat {
class VocatUiDisplay;
}

void ShowClockPage(vocat::VocatUiDisplay* display);
void ShowHomePage(vocat::VocatUiDisplay* display);
void ShowHourglassPage(vocat::VocatUiDisplay* display);
void ShowMusicModulePage(vocat::VocatUiDisplay* display);
void ShowPicturePage(vocat::VocatUiDisplay* display);
void ShowSettingsPage(vocat::VocatUiDisplay* display);
void ShowVideoPage(vocat::VocatUiDisplay* display);
void ShowOpenClawPage(vocat::VocatUiDisplay* display, Application& app);
void ShowTelnetPage(vocat::VocatUiDisplay* display);
