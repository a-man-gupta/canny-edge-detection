#include "l1_rows.hpp"
#include "../kernels/gaussian/gaussian_kernel.hpp"
#include <random>

int main(int argc,char** argv) {
    const int rows=24, cols=256, pixels=rows*cols;
    const bool band = argc==2 && std::strcmp(argv[1],"band")==0;
    const int ring_rows=argc==2 && !band ? std::atoi(argv[1]) : 5;
    if(ring_rows<5 || ring_rows>12) return 2;
    alignas(64) uint8_t input[pixels], actual[pixels], expected[pixels];
    std::mt19937 random(645);
    for(auto& x:input) x=uint8_t(random());
    GaussianWork* work=gaussian_work_create(cols);
    auto q=gaussian_q15(1.0f);
    gaussian_ref_q(cols,rows,input,expected,q);
    auto run=[&]{gaussian_u8(cols,rows,input,actual,q,work);};
    run();
    if(std::memcmp(actual,expected,pixels)) return 1;
    HotLines hot;
    hot.row(input,pixels);hot.row(actual,pixels);
    if (band) {
        // Charge every cache line of the 64-byte-aligned local array, including padding.
        // This separate static range stands in for the kernel's nonescaping stack array.
        alignas(64) static uint8_t reserved_band[28 * 320 * sizeof(int16_t)];
        hot.row(reserved_band,sizeof(reserved_band));
    } else {
        hot.row(gaussian_scratch(work)-2,(cols+4)*sizeof(int16_t));
        for(int i=0;i<ring_rows;++i) hot.row(gaussian_ring_row(work,i),cols*sizeof(int16_t));
    }
    measure_rows(run,hot,pixels,pixels*14,4000,5);
    gaussian_work_destroy(work);
}
