#include "../common/benchmark.hpp"
#include "../kernels/hysteresis/hysteresis_kernel.hpp"
#include "../reference/hysteresis.hpp"
#include <cstdlib>
#include <random>
#include <cstring>
#include <memory>

int main(int argc,char** argv) {
    if(argc!=3) return 2;
    const bool packed=std::strcmp(argv[1],"packed")==0;
    if (!packed && std::strcmp(argv[1],"queue")!=0) return 2;
    const bool dense=std::strcmp(argv[2],"dense")==0;
    if (!dense && std::strcmp(argv[2],"sparse")!=0) return 2;
    constexpr int w=256,h=8,n=w*h;
    std::vector<uint8_t> labels(n),expected(n);
    std::vector<size_t> queue;
    std::mt19937 rng(645);
    for(int y=1;y<h-1;++y) for(int x=1;x<w-1;++x) {
        unsigned v=rng()%100;
        labels[y*w+x]=v<(dense?5:1)?2:v<(dense?78:12)?1:0;
    }
    hysteresis(labels,w,h,expected,queue);
    // Reference work: one strong-label comparison per pixel. For each visited
    // edge, count the weak-label predicate for valid neighbors, then the edge
    // predicate only where short-circuit evaluation sees a weak label.
    unsigned ops=n;
    for(int y=0;y<h;++y) for(int x=0;x<w;++x) if(expected[y*w+x]) {
        for(int dy=-1;dy<=1;++dy) for(int dx=-1;dx<=1;++dx) {
            int r=y+dy,c=x+dx;
            if(r>=0 && r<h && c>=0 && c<w) ops+=1+(labels[r*w+c]==1);
        }
    }
    queue.reserve(n);
    // Each 256-byte row starts at a cache-line boundary. Both kernels use the
    // same buffers, and setup and scalar verification are outside the timer.
    using Buffer = std::unique_ptr<uint8_t, decltype(&std::free)>;
    Buffer input(static_cast<uint8_t*>(std::aligned_alloc(64,n)), &std::free);
    Buffer out(static_cast<uint8_t*>(std::aligned_alloc(64,n)), &std::free);
    if (!input || !out) return 4;
    std::memcpy(input.get(), labels.data(), n);
    std::memset(out.get(), 17, n);
    auto kernel = packed ? hysteresis_slab : hysteresis_kernel;
    auto run=[&]{kernel(w,h,input.get(),out.get(),queue);};
    run();
    if(std::memcmp(out.get(),expected.data(),n)!=0) return 1;
    if(std::getenv("TRACE_ONLY")) return 0;
    CoreCounter timer;
    std::unique_ptr<CoreCounter> pmu;
    const char* event=std::getenv("CANNY_RAW_EVENT");
    if(event) pmu.reset(new CoreCounter(PERF_TYPE_RAW,std::strtoull(event,nullptr,16)));
    for(int trial=0;trial<9;++trial) {
        for(int i=0;i<100;++i) run();
        auto before=pmu?pmu->read():CoreCounter::Sample{};
        auto a=timer.read(); for(int i=0;i<1000;++i) run(); auto b=timer.read();
        auto after=pmu?pmu->read():CoreCounter::Sample{};
        if(after.running-before.running!=after.enabled-before.enabled) return 3;
        if(b.running-a.running!=b.enabled-a.enabled) return 3;
        double clocks=double(b.cycles-a.cycles)/1000;
        if(pmu) {
            std::printf("%s,%s,%s,%d,%.5f\n",argv[1],argv[2],event,trial,
                        double(after.cycles-before.cycles)/(b.cycles-a.cycles));
            continue;
        }
        std::printf("%s,%s,%d,%u,%.3f,%.5f\n",argv[1],argv[2],trial,ops,clocks,ops/clocks);
    }
}
