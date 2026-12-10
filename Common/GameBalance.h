#pragma once

// 게임 수치 (서버가 쓰고, 2D 테스트 클라이언트가 감지 범위 표시에 같이 쓴다)
// 거리와 속도는 월드 단위, 속도는 초당.

namespace balance
{
// 플레이어
constexpr float kPlayerSpeed = 360.f; // 초당 이동 거리 (예전 300)

// 무기: 한 발(샷건은 한 알)당 데미지, 발사 간격(초), 탄창
struct WeaponStats
{
    float damage;
    float attackSpeed;
    short maxAmmo;
};
constexpr WeaponStats kRifle{10.f, 0.15f, 30};  // 예전 7
constexpr WeaponStats kShotgun{7.f, 0.5f, 7};   // 예전 5 (한 알)
constexpr WeaponStats kSniper{70.f, 1.0f, 5};   // 예전 40 (부활 후에는 50 으로 서로 달랐음)

// 몬스터: 감지 범위(이 안에 들어온 플레이어를 쫓기 시작), 공격 사거리, 속도
struct MonsterStats
{
    int hp;
    float sight;
    float attackRange;
    float speed;
    long long coolTimeMs;
};
constexpr MonsterStats kMagma{200, 1800.f, 1300.f, 480.f, 1000}; // 감지 예전 1500
constexpr MonsterStats kGolem{3500, 1500.f, 300.f, 600.f, 1800}; // 감지 예전 350 (보스 방 안이면 거의 다 보임)
constexpr MonsterStats kOgre{250, 1000.f, 150.f, 480.f, 1000};   // 감지 예전 500
} // namespace balance
