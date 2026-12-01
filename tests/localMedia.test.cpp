#include "../src/LocalMedia.hpp"
#include "../src/AudioCache.hpp"
#include "../src/LocalImport.hpp"
#include "../src/TrackOrder.hpp"
#include <cassert>
#include <chrono>
#include <future>

using namespace mr::local;

static void write(std::filesystem::path const& path,Bytes const& bytes) {
    std::ofstream stream(path,std::ios::binary);
    assert(stream.write(reinterpret_cast<char const*>(bytes.data()),static_cast<std::streamsize>(bytes.size())));
}

int main() {
    const Bytes cover {0x89,'P','N','G',0x0d,0x0a,0x1a,0x0a,0,0,0,13,'I','H','D','R',0,0,1,0,0,0,0,128};
    auto wide=cover;
    wide[18]=4;
    assert(safeImage(cover) && safeImage(wide));
    auto tooLarge=cover; tooLarge[17]=0xff;
    assert(!safeImage(tooLarge));
    assert(!safeImage(Bytes{0x89,'P','N','G',0,0,0,0}));

    auto temp=std::filesystem::temp_directory_path()/
        ("music-rooms-test-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    assert(std::filesystem::create_directory(temp));
    auto file=temp/"12345.mp3", front=temp/"12345-cover.png", banner=temp/"12345-banner.png";
    Bytes frame {0,'i','m','a','g','e','/','p','n','g',0,3,0};
    frame.insert(frame.end(),cover.begin(),cover.end());
    auto frameSize=static_cast<uint8_t>(frame.size());
    Bytes id3 {'I','D','3',3,0,0,0,0,0,static_cast<uint8_t>(frameSize+10),
        'A','P','I','C',0,0,0,frameSize,0,0};
    id3.insert(id3.end(),frame.begin(),frame.end());
    write(file,id3);
    assert(readArt(file.string()).cover==cover);
    write(front,cover);
    write(banner,wide);
    auto images=readArt(file.string());
    assert(images.cover==cover && images.banner==wide);
    auto sub=temp/"my albums";
    assert(std::filesystem::create_directory(sub));
    auto extra = sub/std::filesystem::path(u8"Crepúsculo.FLAC");
    write(extra,{1,2,3});
    auto scan=scanAudio({temp},true,4,[]{return false;});
    assert(scan.files.size()==2 && !scan.limited);
    assert(scan.files[1].title==utf8(extra.stem()));
    scan=scanAudio({file,extra,file,front},false,4,[]{return false;});
    assert(scan.files.size()==2);
    scan=scanAudio({temp},true,1,[]{return false;});
    assert(scan.files.size()==1 && scan.limited);
    assert(scanAudio({temp},true,4,[]{return true;}).files.empty());
    assert(std::filesystem::remove(extra)); assert(std::filesystem::remove(sub));
    assert(std::filesystem::remove(file)); assert(std::filesystem::remove(front)); assert(std::filesystem::remove(banner));
    auto volatileAudio=temp/("mr-cache-"+std::string(64,'a')+".mp3");
    auto partial=volatileAudio; partial+=".part";
    auto device=temp/"discord-device.dat",savedPlayer=temp/"saved.json",localSong=temp/"my-song.mp3";
    for (auto path:{volatileAudio,partial,device,savedPlayer,localSong}) write(path,{0});
    mr::cache::sweep(temp,false);
    assert(!std::filesystem::exists(volatileAudio) && !std::filesystem::exists(partial));
    for (auto path:{device,savedPlayer,localSong}) assert(std::filesystem::remove(path));
    assert(std::filesystem::remove(temp));

    std::vector<int> list{1,2,3,4,5,6};
    assert(mr::order::move(list,1,3) && (list==std::vector<int>{1,3,4,2,5,6}));
    assert(mr::order::relocated(1,1,3)==3 && mr::order::relocated(2,1,3)==1);
    assert(mr::order::move(list,5,0) && (list==std::vector<int>{6,1,3,4,2,5}));
    assert(mr::order::relocated(4,5,0)==5 && !mr::order::move(list,20,0));

    auto& worker=Worker::get();
    std::promise<std::thread::id> started;
    std::promise<void> release;
    std::promise<int> result;
    auto ready=started.get_future();
    auto done=release.get_future();
    auto latest=result.get_future();
    worker.queue(Worker::Audio,[&] { started.set_value(std::this_thread::get_id()); done.wait(); });
    assert(ready.wait_for(std::chrono::seconds(2))==std::future_status::ready);
    auto workerId=ready.get();
    assert(workerId!=std::this_thread::get_id());
    worker.queue(Worker::Artwork,[&] { result.set_value(1); });
    worker.queue(Worker::Artwork,[&] { assert(std::this_thread::get_id()==workerId); result.set_value(2); });
    release.set_value();
    assert(latest.wait_for(std::chrono::seconds(2))==std::future_status::ready && latest.get()==2);
    bool restored=false;
    worker.stop([&] { assert(std::this_thread::get_id()==workerId); restored=true; });
    assert(restored);
}
