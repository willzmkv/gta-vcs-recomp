// VCS movies (docs/NATIVE_PORT_ROADMAP.md milestone 5): STINGS.PSS and INTRO.PSS played natively.
#pragma once

#include <map>
#include <string>

class PS2Runtime;

namespace vcs
{
    // Replaces CMoviePlayer::Play (0x40D8B8): the PSS file from the disc, demuxed here, MPEG-2 video decoded with
    // FFmpeg and shown by the presenter at 4:3, its PCM sound mixed into the audio output (the clock the video
    // follows). Start / Cross skip where the game allows it (the intro, not the logos).
    void installMovieHooks(PS2Runtime &runtime);

    // Wide movies from the mods (`MOVIES/INTRO.PSS`, `STINGS.PSS`: MPEG-2 video of any size, the disc's sound format), played in
    // place of the disc's when the game's shape is wider than 4:3, at the shape of their pixels. By upper-case file name. Any thread.
    void setMovieFiles(std::map<std::string, std::string> files);

    // Display > Intro movies: skip both (the logos and the intro) when on. Any thread.
    void setSkipIntroMovies(bool skip);
}
