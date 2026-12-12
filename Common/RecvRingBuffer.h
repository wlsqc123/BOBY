#pragma once

#include <cstring>

// 수신 전용 원형 버퍼 (링 버퍼)
//
// 기존 방식은 처리하고 남은 불완전한 패킷을 매번 버퍼 앞으로 memmove 했다.
// 링 버퍼는 read/write 위치만 옮기므로 남은 데이터를 복사하지 않는다.
//
//  - WSARecv 는 GetWritableRegions() 가 돌려주는 최대 2개의 빈 구간에 바로 쓴다.
//    (버퍼 끝에서 처음으로 넘어갈 때 빈 공간이 둘로 나뉘기 때문)
//  - 패킷이 버퍼 끝과 처음에 걸쳐 있을 때만 Peek() 으로 임시 버퍼에 이어 붙인다.
//
// Windows API 에 의존하지 않으므로 단독으로 테스트할 수 있다.
template <int CAPACITY>
class RecvRingBuffer
{
    static_assert(CAPACITY > 0, "CAPACITY must be positive");

public:
    void Reset()
    {
        read_pos_ = 0;
        write_pos_ = 0;
        used_ = 0;
    }

    int Capacity() const { return CAPACITY; }
    int Used() const { return used_; }
    int Free() const { return CAPACITY - used_; }

    // 비어 있는 구간을 최대 2개 돌려준다. 반환값은 구간 개수(0~2).
    int GetWritableRegions(char *bufs[2], int lens[2])
    {
        int free_size = Free();
        if (free_size == 0)
            return 0;

        int first = CAPACITY - write_pos_;
        if (first > free_size)
            first = free_size;

        bufs[0] = reinterpret_cast<char *>(data_) + write_pos_;
        lens[0] = first;
        if (first == free_size)
            return 1;

        bufs[1] = reinterpret_cast<char *>(data_);
        lens[1] = free_size - first;
        return 2;
    }

    // WSARecv 로 n 바이트를 받은 뒤 호출한다.
    void CommitWrite(int n)
    {
        write_pos_ = (write_pos_ + n) % CAPACITY;
        used_ += n;
    }

    // 읽기 위치부터 len 바이트를 소비하지 않고 dst 로 복사한다. (경계 걸침 처리)
    bool Peek(void *dst, int len) const
    {
        if (len < 0 || len > used_)
            return false;

        int first = CAPACITY - read_pos_;
        if (first > len)
            first = len;

        std::memcpy(dst, data_ + read_pos_, first);
        if (len > first)
            std::memcpy(static_cast<unsigned char *>(dst) + first, data_, len - first);
        return true;
    }

    // 읽기 위치부터 len 바이트가 버퍼 안에서 연속이면 그 포인터를, 아니면 nullptr 를 돌려준다.
    unsigned char *ContiguousRead(int len)
    {
        if (len < 0 || len > used_ || read_pos_ + len > CAPACITY)
            return nullptr;
        return data_ + read_pos_;
    }

    // 버퍼에 쌓인 완전한 패킷을 모두 꺼내 on_packet(unsigned char *packet) 으로 넘긴다.
    // 패킷의 첫 4바이트는 int size (패킷 전체 크기) 라고 가정한다.
    // size 가 [min_size, max_size] 를 벗어나면 비정상 패킷으로 보고 false 를 돌려준다.
    template <typename OnPacket>
    bool DispatchPackets(int min_size, int max_size, OnPacket &&on_packet)
    {
        if (max_size > CAPACITY)
            max_size = CAPACITY;

        alignas(8) unsigned char temp[CAPACITY];

        while (used_ >= static_cast<int>(sizeof(int)))
        {
            int packet_size;
            Peek(&packet_size, sizeof(int));

            if (packet_size < min_size || packet_size > max_size)
                return false;

            if (used_ < packet_size)
                break; // 불완전한 패킷: 나머지가 올 때까지 대기 (복사 없음)

            unsigned char *packet = ContiguousRead(packet_size);
            if (packet == nullptr)
            {
                // 버퍼 끝과 처음에 걸친 패킷만 임시 버퍼에 이어 붙인다.
                Peek(temp, packet_size);
                packet = temp;
            }

            on_packet(packet);
            Consume(packet_size);
        }
        return true;
    }

    // 처리한 len 바이트를 버린다.
    void Consume(int len)
    {
        read_pos_ = (read_pos_ + len) % CAPACITY;
        used_ -= len;
        if (used_ == 0)
        {
            // 비었으면 처음으로 되돌려서 이후 패킷이 경계에 걸칠 확률을 줄인다.
            read_pos_ = 0;
            write_pos_ = 0;
        }
    }

private:
    alignas(8) unsigned char data_[CAPACITY];
    int read_pos_ = 0;
    int write_pos_ = 0;
    int used_ = 0;
};
