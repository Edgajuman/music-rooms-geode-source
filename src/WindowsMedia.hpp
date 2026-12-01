#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mr::system_media {
struct Session {
    std::string id,app,title,artist;
    unsigned position=0,duration=0;
    int volume=-1;
    bool playing=false,play=false,pause=false,previous=false,next=false,seek=false,muted=false,media=false;
};

struct Snapshot {
    std::vector<Session> sessions;
    Session current;
    std::shared_ptr<std::vector<std::uint8_t> const> art;
    std::string status;
};

enum class Command { Select,Toggle,Previous,Next,Seek,Volume,Mute,Refresh };
std::shared_ptr<Snapshot const> snapshot();
void request(Command command,int value=0,std::string id={});
void pump(bool enabled,bool visible,float sceneGain);
void stopOnWorker();
}
