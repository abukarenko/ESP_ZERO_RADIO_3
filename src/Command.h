#pragma once

#include "main.h"

void trimInPlace(char *text);
void serialTask(void *);
void startSerialTask();
void printInfo();
void printStations();
void printFreeStationSlots();
bool processWiFiCommand(char *line, const String &command);
void processSet(char *arguments);
void processCommand(char *line);
void readSerialCommands();
