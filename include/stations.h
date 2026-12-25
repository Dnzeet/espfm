#pragma once

#include <Arduino.h>
#include <vector>

struct RadioStation {
    String name;
    String genre;
    String url;
};

static const RadioStation BUILTIN_STATIONS[] = {
    { "Groove Salad",     "Ambient",    "http://ice1.somafm.com/groovesalad-128-mp3" },
    { "Drone Zone",       "Space",      "http://ice1.somafm.com/dronezone-128-mp3" },
    { "Lush",             "Chill",      "http://ice1.somafm.com/lush-128-mp3" },
    { "Secret Agent",     "Lounge",     "http://ice1.somafm.com/secretagent-128-mp3" },
    { "DEF CON Radio",    "Electronic", "http://ice1.somafm.com/defcon-128-mp3" },
    { "Beat Blender",     "Deep House", "http://ice1.somafm.com/beatblender-128-mp3" },
    { "Suburbs of Goa",   "World",      "http://ice1.somafm.com/suburbsofgoa-128-mp3" },
    { "Space Station",    "Electro",    "http://ice1.somafm.com/spacestation-128-mp3" },
    { "Illinois Street",  "Retro",      "http://ice1.somafm.com/illstreet-128-mp3" },
    { "Radio Paradise",   "Eclectic",   "http://stream.radioparadise.com/mp3-128" },
    { "Boot Liquor",      "Americana",  "http://ice1.somafm.com/bootliquor-128-mp3" },
    { "Indie Pop Rocks",  "Indie",      "http://ice1.somafm.com/indiepop-128-mp3" }
};

static const size_t BUILTIN_STATION_COUNT = sizeof(BUILTIN_STATIONS) / sizeof(BUILTIN_STATIONS[0]);
