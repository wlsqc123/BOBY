// RecvRingBuffer 단독 테스트 (서버 프로젝트와 별개로 빌드)
//   g++ -std=c++17 -fsanitize=address,undefined -I.. RecvRingBufferTest.cpp -o ring_test && ./ring_test
//   (MSVC: cl /std:c++17 /EHsc /I.. RecvRingBufferTest.cpp)
#include "RecvRingBuffer.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using Bytes = std::vector<unsigned char>;

static Bytes MakePacket(int size, unsigned seed)
{
    Bytes p(size);
    std::memcpy(p.data(), &size, sizeof(int));
    for (int i = sizeof(int); i < size; ++i)
        p[i] = static_cast<unsigned char>((seed * 31 + i * 7) & 0xFF);
    return p;
}

// WSARecv 처럼 빈 구간(최대 2개)에 순서대로 n 바이트를 채운다.
template <int CAP>
static int SimRecv(RecvRingBuffer<CAP> &ring, const Bytes &stream, size_t &off, int want)
{
    char *bufs[2];
    int lens[2];
    int cnt = ring.GetWritableRegions(bufs, lens);
    int written = 0;
    for (int i = 0; i < cnt && want > 0 && off < stream.size(); ++i)
    {
        int n = lens[i];
        if (n > want) n = want;
        if (n > static_cast<int>(stream.size() - off)) n = static_cast<int>(stream.size() - off);
        std::memcpy(bufs[i], stream.data() + off, n);
        off += n;
        want -= n;
        written += n;
    }
    ring.CommitWrite(written);
    return written;
}

template <int CAP>
static void Fuzz(int iterations, int max_pkt, int max_chunk, unsigned seed)
{
    std::mt19937 rng(seed);
    for (int it = 0; it < iterations; ++it)
    {
        std::vector<Bytes> sent;
        Bytes stream;
        int count = 1 + rng() % 60;
        for (int i = 0; i < count; ++i)
        {
            int size = 8 + rng() % (max_pkt - 7);
            sent.push_back(MakePacket(size, rng()));
            stream.insert(stream.end(), sent.back().begin(), sent.back().end());
        }

        RecvRingBuffer<CAP> ring;
        std::vector<Bytes> got;
        size_t off = 0;
        int guard = 0;
        while (off < stream.size())
        {
            int want = 1 + rng() % max_chunk;
            SimRecv(ring, stream, off, want);
            bool ok = ring.DispatchPackets(8, CAP, [&](unsigned char *p) {
                int sz;
                std::memcpy(&sz, p, sizeof(int));
                got.emplace_back(p, p + sz);
            });
            assert(ok);
            assert(++guard < 1000000);
        }
        assert(ring.Used() == 0);
        assert(got == sent);
    }
}

int main()
{
    // 1. 패킷 하나가 한 번에 도착
    {
        RecvRingBuffer<64> r;
        Bytes s = MakePacket(20, 1);
        size_t off = 0;
        SimRecv(r, s, off, 100);
        int n = 0;
        assert(r.DispatchPackets(8, 64, [&](unsigned char *p) { assert(std::memcmp(p, s.data(), 20) == 0); ++n; }));
        assert(n == 1 && r.Used() == 0);
    }
    // 2. 헤더(4바이트)마저 쪼개져 1바이트씩 도착
    {
        RecvRingBuffer<64> r;
        Bytes s = MakePacket(12, 2);
        size_t off = 0;
        int n = 0;
        for (int i = 0; i < 12; ++i)
        {
            SimRecv(r, s, off, 1);
            assert(r.DispatchPackets(8, 64, [&](unsigned char *) { ++n; }));
            assert(n == (i == 11 ? 1 : 0));
        }
    }
    // 3. 경계에 걸친 패킷: 내용이 정확히 이어 붙여지는지
    {
        RecvRingBuffer<32> r;
        Bytes a = MakePacket(24, 3), b = MakePacket(20, 4);
        Bytes s = a;
        s.insert(s.end(), b.begin(), b.end());
        size_t off = 0;
        std::vector<Bytes> got;
        auto cb = [&](unsigned char *p) { int sz; std::memcpy(&sz, p, 4); got.emplace_back(p, p + sz); };
        SimRecv(r, s, off, 28);              // a 전체 + b 의 앞 4바이트
        assert(r.DispatchPackets(8, 32, cb)); // a 처리, b 는 대기 (read_pos=24)
        assert(got.size() == 1 && r.Used() == 4);
        char *bufs[2]; int lens[2];
        assert(r.GetWritableRegions(bufs, lens) == 2); // 빈 공간이 둘로 나뉨
        SimRecv(r, s, off, 100);             // b 나머지 16바이트: 4 + 12 로 나뉘어 써짐
        assert(r.DispatchPackets(8, 32, cb));
        assert(got.size() == 2 && got[0] == a && got[1] == b);
    }
    // 4. 비정상 크기 거부
    for (int bad : {0, -1, 7, 65, 1 << 30})
    {
        RecvRingBuffer<64> r;
        Bytes s(8, 0);
        std::memcpy(s.data(), &bad, 4);
        size_t off = 0;
        SimRecv(r, s, off, 8);
        assert(!r.DispatchPackets(8, 64, [](unsigned char *) { assert(false); }));
    }
    // 5. 버퍼 크기와 똑같은 패킷
    {
        RecvRingBuffer<64> r;
        Bytes s = MakePacket(64, 5);
        size_t off = 0;
        int n = 0;
        SimRecv(r, s, off, 30);
        assert(r.DispatchPackets(8, 64, [&](unsigned char *) { ++n; }) && n == 0);
        SimRecv(r, s, off, 100);
        assert(r.Free() == 0 || n == 0);
        assert(r.DispatchPackets(8, 64, [&](unsigned char *p) { assert(std::memcmp(p, s.data(), 64) == 0); ++n; }));
        assert(n == 1);
    }
    // 6. 무작위 퍼즈: 무작위 크기 패킷을 무작위 크기로 쪼개 받아도 순서/내용 보존
    Fuzz<64>(3000, 64, 70, 11);
    Fuzz<256>(2000, 200, 300, 22);
    Fuzz<4096>(300, 1500, 5000, 33);

    std::puts("ALL TESTS PASSED");
    return 0;
}
