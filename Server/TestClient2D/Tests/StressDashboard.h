#pragma once

// 부하 / 스트레스 테스트 실시간 대시보드 (LoadTest 가 띄운다)
//
//  - 작은 HTTP 서버: http://localhost:<port>/ 는 그래프 화면, /data 는 지금까지의 측정값(JSON). 화면은 1초마다 /data 를 읽는다.
//  - 끝나면 같은 화면에 데이터를 넣은 HTML 파일을 남긴다 (서버 없이 열림).
//  - 외부 라이브러리 없이 캔버스로 그린다 (오프라인에서도 열림).

#include "GameSession.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dash
{
// 서버 틱 구간 (TCPServer CSV 의 ph_* 열과 같은 순서)
constexpr int kPhases = 7;
static const char *const kPhaseNames[kPhases] = {"lock wait", "monsters", "projectiles", "snapshot",
                                                 "fanout",    "send prep", "WSASend"};

// 1초마다 한 점
struct Point
{
    double t = 0;          // 시작부터 초
    int step = -1;         // 측정 중인 단계 (-1: 늘리는 중)
    int target = 0;        // 이 단계의 목표 인원
    int connected = 0, inGame = 0, dropped = 0;
    double snapRate = 0;   // 게임 중인 클라이언트 하나가 받은 초당 스냅샷 (평균)
    double kbIn = 0;       // 봇 전체가 받은 KB/s
    double lat50 = -1, lat99 = -1, gap99 = -1, botLoop99 = 0;
    bool hasServer = false;
    double tickAvg = 0, tickP99 = 0, tickMax = 0, overrunPct = 0, kbOut = 0;
    int serverUsers = 0;
    bool hasPhases = false;
    double phases[kPhases] = {};
    // 장기 실행: 서버 프로세스 메모리 / 핸들, 봇이 스스로 나간 누적 수, 지금 로비에서 60초 넘게 기다리는 봇
    double privateMb = -1, workingSetMb = -1;
    long long handles = -1, leaves = 0;
    int stuck = 0;
};

// 끝난 단계 하나 (표와 확장성 그래프)
struct Step
{
    int target = 0, reached = 0, dropped = 0;
    double rateAvg = 0, rateMin = 0, gap99 = 0, lat50 = 0, lat99 = 0, loop99 = 0;
    bool hasServer = false;
    double tickAvg = 0, tickP99 = 0, tickMax = 0, overrunPct = 0, kbOut = 0;
    bool hasPhases = false;
    double phases[kPhases] = {};
    std::string verdict; // 비어 있으면 통과
};

inline std::string Num(double v)
{
    char b[32];
    std::snprintf(b, sizeof(b), "%.6g", v);
    return b;
}

inline std::string Esc(const std::string &s)
{
    std::string o;
    for (char c : s)
    {
        if (c == '"' || c == '\\')
            o += '\\';
        if (c == '\n')
        {
            o += "\\n";
            continue;
        }
        o += c;
    }
    return o;
}

class Dashboard
{
public:
    std::string title = "BOBY stress test";

    // verdict: 결과 카드에 보일 한 줄, bad: 빨간색으로 표시
    void SetPhase(const std::string &phase, const std::string &verdict = std::string(), bool bad = false)
    {
        std::lock_guard<std::mutex> lg(m_);
        phase_ = phase;
        verdict_ = verdict;
        bad_ = bad;
    }
    void SetHeld(int held, int current)
    {
        std::lock_guard<std::mutex> lg(m_);
        held_ = held;
        current_ = current;
    }
    void AddPoint(const Point &p)
    {
        std::lock_guard<std::mutex> lg(m_);
        points_.push_back(p);
    }
    void AddStep(const Step &s)
    {
        std::lock_guard<std::mutex> lg(m_);
        steps_.push_back(s);
    }

    std::string Json()
    {
        std::lock_guard<std::mutex> lg(m_);
        std::string j = "{\"title\":\"" + Esc(title) + "\",\"phase\":\"" + Esc(phase_) + "\",\"verdict\":\"" +
                        Esc(verdict_) + "\",\"bad\":" + (bad_ ? "true" : "false") + ",\"held\":" + std::to_string(held_) +
                        ",\"current\":" + std::to_string(current_) + ",\"points\":[";
        for (size_t i = 0; i < points_.size(); ++i)
        {
            const Point &p = points_[i];
            if (i)
                j += ',';
            j += "[" + Num(p.t) + "," + std::to_string(p.step) + "," + std::to_string(p.target) + "," +
                 std::to_string(p.connected) + "," + std::to_string(p.inGame) + "," + std::to_string(p.dropped) + "," +
                 Num(p.snapRate) + "," + Num(p.kbIn) + "," + Num(p.lat50) + "," + Num(p.lat99) + "," + Num(p.gap99) +
                 "," + Num(p.botLoop99) + "," + (p.hasServer ? "1" : "0") + "," + Num(p.tickAvg) + "," +
                 Num(p.tickP99) + "," + Num(p.tickMax) + "," + Num(p.overrunPct) + "," + Num(p.kbOut) + "," +
                 std::to_string(p.serverUsers) + "," + Phases(p.hasPhases, p.phases) + "," + Num(p.privateMb) + "," +
                 Num(p.workingSetMb) + "," + std::to_string(p.handles) + "," + std::to_string(p.leaves) + "," +
                 std::to_string(p.stuck) + "]";
        }
        j += "],\"steps\":[";
        for (size_t i = 0; i < steps_.size(); ++i)
        {
            const Step &s = steps_[i];
            if (i)
                j += ',';
            j += "{\"target\":" + std::to_string(s.target) + ",\"reached\":" + std::to_string(s.reached) +
                 ",\"dropped\":" + std::to_string(s.dropped) + ",\"rateAvg\":" + Num(s.rateAvg) +
                 ",\"rateMin\":" + Num(s.rateMin) + ",\"gap99\":" + Num(s.gap99) + ",\"lat50\":" + Num(s.lat50) +
                 ",\"lat99\":" + Num(s.lat99) + ",\"loop99\":" + Num(s.loop99) +
                 ",\"hasServer\":" + (s.hasServer ? "true" : "false") + ",\"tickAvg\":" + Num(s.tickAvg) +
                 ",\"tickP99\":" + Num(s.tickP99) + ",\"tickMax\":" + Num(s.tickMax) +
                 ",\"overrunPct\":" + Num(s.overrunPct) + ",\"kbOut\":" + Num(s.kbOut) +
                 ",\"phases\":" + Phases(s.hasPhases, s.phases) + ",\"verdict\":\"" +
                 Esc(s.verdict) + "\"}";
        }
        j += "]}";
        return j;
    }

    static std::string Phases(bool has, const double *v)
    {
        if (!has)
            return "null";
        std::string j = "[";
        for (int i = 0; i < kPhases; ++i)
            j += (i ? "," : "") + Num(v[i]);
        return j + "]";
    }

    // 데이터를 넣은 HTML (파일로 저장, 서버 없이 열림)
    std::string StaticHtml() { return Page("window.STATIC_DATA = " + Json() + ";"); }

    bool Start(int port)
    {
        listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_ == kInvalidSocket)
            return false;
        int one = 1;
        setsockopt(listen_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&one), sizeof(one));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<unsigned short>(port));
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(listen_, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0 || listen(listen_, 16) != 0)
        {
            net::CloseSocket(listen_);
            listen_ = kInvalidSocket;
            return false;
        }
        running_ = true;
        thread_ = std::thread([this] { Serve(); });
        return true;
    }

    void Stop()
    {
        running_ = false;
        if (thread_.joinable())
            thread_.join();
        if (listen_ != kInvalidSocket)
            net::CloseSocket(listen_);
        listen_ = kInvalidSocket;
    }

private:
    void Serve()
    {
        while (running_)
        {
            fd_set set;
            FD_ZERO(&set);
            FD_SET(listen_, &set);
            timeval tv{0, 200000};
            if (select(static_cast<int>(listen_) + 1, &set, nullptr, nullptr, &tv) <= 0)
                continue;
            socket_t c = accept(listen_, nullptr, nullptr);
            if (c == kInvalidSocket)
                continue;
            char req[2048] = {};
            const int n = static_cast<int>(recv(c, req, sizeof(req) - 1, 0));
            const std::string r = n > 0 ? std::string(req, static_cast<size_t>(n)) : std::string();
            std::string body, type = "text/html; charset=utf-8";
            if (r.compare(0, 9, "GET /data") == 0)
            {
                body = Json();
                type = "application/json";
            }
            else
                body = Page("window.STATIC_DATA = null;");
            const std::string head = "HTTP/1.1 200 OK\r\nContent-Type: " + type +
                                     "\r\nCache-Control: no-store\r\nConnection: close\r\nContent-Length: " +
                                     std::to_string(body.size()) + "\r\n\r\n";
            SendAll(c, head);
            SendAll(c, body);
            net::CloseSocket(c);
        }
    }

    static void SendAll(socket_t c, const std::string &s)
    {
        size_t off = 0;
        while (off < s.size())
        {
            const int n = static_cast<int>(send(c, s.data() + off, static_cast<int>(s.size() - off), 0));
            if (n <= 0)
                return;
            off += static_cast<size_t>(n);
        }
    }

    std::string Page(const std::string &data_script)
    {
        static const char *kPage = R"HTML(<!doctype html>
<html lang="ko"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>Stress test</title>
<style>
:root{--bg:#f6f7f9;--card:#fff;--fg:#1d2330;--dim:#6b7383;--line:#e3e6eb;--a:#2f6fdf;--b:#e0662e;--c:#2a9d6f;--d:#8a5cd6;--e:#c9a227;--f:#d0508f;--g:#5a6578;--bad:#d23b3b;--ok:#2a9d6f}
@media (prefers-color-scheme:dark){:root{--bg:#14171d;--card:#1c2028;--fg:#e6e9ef;--dim:#9aa3b2;--line:#2c323d;--a:#6ea2ff;--b:#ff9a62;--c:#4fd19c;--d:#b591ff;--e:#e8c85a;--f:#f27fb5;--g:#9aa3b2;--bad:#ff6b6b;--ok:#4fd19c}}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:14px/1.45 system-ui,-apple-system,"Segoe UI","Malgun Gothic",sans-serif}
header{padding:20px 16px 8px;max-width:1200px;margin:0 auto}h1{font-size:20px;margin:0 0 4px}
.sub{color:var(--dim)}.cards{display:grid;grid-template-columns:repeat(auto-fit,minmax(170px,1fr));gap:12px;max-width:1200px;margin:12px auto;padding:0 16px}
.card{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:12px 14px}.card .k{color:var(--dim);font-size:12px}.card .v{font-size:22px;font-weight:600;margin-top:2px}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(360px,1fr));gap:12px;max-width:1200px;margin:0 auto;padding:0 16px}
.chart{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:10px 12px}.chart h2{font-size:13px;margin:0 0 6px;font-weight:600}
canvas{width:100%;height:220px;display:block}.legend{display:flex;gap:12px;flex-wrap:wrap;font-size:12px;color:var(--dim);margin-top:4px}
.legend i{display:inline-block;width:10px;height:3px;margin-right:4px;vertical-align:middle}
table{width:100%;border-collapse:collapse;font-size:13px}th,td{text-align:right;padding:6px 8px;border-bottom:1px solid var(--line);white-space:nowrap}
th{color:var(--dim);font-weight:500}td.l,th.l{text-align:left;white-space:normal}.wrap{max-width:1200px;margin:12px auto 40px;padding:0 16px}
.tbl{background:var(--card);border:1px solid var(--line);border-radius:10px;overflow-x:auto}.bad{color:var(--bad)}.ok{color:var(--ok)}
.note{color:var(--dim);font-size:12px;margin-top:8px}
</style></head><body>
<header><h1 id="title">Stress test</h1><div class="sub" id="phase">waiting for data...</div></header>
<div class="cards">
<div class="card"><div class="k">게임 중인 클라이언트</div><div class="v" id="c-ingame">-</div></div>
<div class="card"><div class="k">기준 안에서 버틴 최대 인원</div><div class="v" id="c-held">-</div></div>
<div class="card"><div class="k">서버 틱 p99 (최근 1초)</div><div class="v" id="c-tick">-</div></div>
<div class="card"><div class="k">입력 지연 p99 (최근 1초)</div><div class="v" id="c-lat">-</div></div>
<div class="card"><div class="k">결과</div><div class="v" id="c-verdict" style="font-size:15px">-</div></div>
</div>
<div class="grid">
<div class="chart"><h2>확장성: 인원별 서버 틱 p99 · 입력 지연 p99 (단계마다)</h2><canvas id="g-scale"></canvas><div class="legend" id="l-scale"></div></div>
<div class="chart"><h2>서버 틱 구간별 (ms, 틱 한 번 평균, 단계마다)</h2><canvas id="g-pstep"></canvas><div class="legend" id="l-pstep"></div></div>
<div class="chart"><h2>서버 틱 구간별 (ms, 1초마다)</h2><canvas id="g-ptime"></canvas><div class="legend" id="l-ptime"></div></div>
<div class="chart" id="c-mem"><h2>서버 메모리 (MB, 장기 실행에서 계속 늘면 누수)</h2><canvas id="g-mem"></canvas><div class="legend" id="l-mem"></div></div>
<div class="chart" id="c-hnd"><h2>서버 핸들 수 · 봇 재접속 (누적)</h2><canvas id="g-hnd"></canvas><div class="legend" id="l-hnd"></div></div>
<div class="chart"><h2>클라이언트 수</h2><canvas id="g-clients"></canvas><div class="legend" id="l-clients"></div></div>
<div class="chart"><h2>서버 틱 (ms, 예산 16.7)</h2><canvas id="g-tick"></canvas><div class="legend" id="l-tick"></div></div>
<div class="chart"><h2>클라이언트 하나가 받은 스냅샷 / 초 (서버는 30)</h2><canvas id="g-snap"></canvas><div class="legend" id="l-snap"></div></div>
<div class="chart"><h2>입력 지연 (ms)</h2><canvas id="g-lat"></canvas><div class="legend" id="l-lat"></div></div>
<div class="chart"><h2>트래픽 (KB/s)</h2><canvas id="g-kb"></canvas><div class="legend" id="l-kb"></div></div>
<div class="chart"><h2>봇 루프 p99 (ms, 5 를 넘으면 봇 쪽 CPU 부족)</h2><canvas id="g-bot"></canvas><div class="legend" id="l-bot"></div></div>
</div>
<div class="wrap"><div class="tbl"><table id="steps"></table></div>
<div class="note">서버 틱은 TCPServer --stats CSV 를 LoadTest --server-stats 로 넘겼을 때만 나옵니다. 같은 PC 에서 서버와 봇을 돌리면 봇 루프가 길어질수록 지연 값이 실제보다 크게 나옵니다.</div></div>
<script>
__DATA__
const css=n=>getComputedStyle(document.documentElement).getPropertyValue(n).trim();
function chart(id,series,opt){
 const cv=document.getElementById(id),dpr=window.devicePixelRatio||1,W=cv.clientWidth,H=cv.clientHeight;
 cv.width=W*dpr;cv.height=H*dpr;const g=cv.getContext('2d');g.scale(dpr,dpr);g.clearRect(0,0,W,H);
 const L=44,R=10,T=8,B=22,pw=W-L-R,ph=H-T-B;let xs=[],ys=[];
 series.forEach(s=>s.data.forEach(p=>{if(p[1]!=null&&p[1]>=0){xs.push(p[0]);ys.push(p[1]);}}));
 (opt.lines||[]).forEach(l=>ys.push(l.y));
 const x0=xs.length?Math.min(...xs):0,x1=xs.length?Math.max(...xs):1,y1=Math.max(1,...ys)*1.1;
 const X=x=>L+(x1>x0?(x-x0)/(x1-x0):0)*pw,Y=y=>T+ph-(y/y1)*ph;
 g.strokeStyle=css('--line');g.fillStyle=css('--dim');g.font='11px system-ui';g.lineWidth=1;
 for(let i=0;i<=4;i++){const y=y1*i/4,py=Y(y);g.beginPath();g.moveTo(L,py);g.lineTo(W-R,py);g.stroke();g.fillText(y>=100?y.toFixed(0):y.toFixed(1),4,py+4);}
 for(let i=0;i<=5;i++){const x=x0+(x1-x0)*i/5;g.fillText(opt.xfmt?opt.xfmt(x):x.toFixed(0),X(x)-10,H-6);}
 (opt.lines||[]).forEach(l=>{g.save();g.setLineDash([5,4]);g.strokeStyle=css('--bad');g.beginPath();g.moveTo(L,Y(l.y));g.lineTo(W-R,Y(l.y));g.stroke();g.restore();});
 series.forEach(s=>{g.strokeStyle=css(s.color);g.fillStyle=css(s.color);g.lineWidth=2;g.beginPath();let on=false;
  s.data.forEach(p=>{if(p[1]==null||p[1]<0){on=false;return;}const px=X(p[0]),py=Y(p[1]);if(!on){g.moveTo(px,py);on=true;}else g.lineTo(px,py);});g.stroke();
  if(opt.dots)s.data.forEach(p=>{if(p[1]!=null&&p[1]>=0){g.beginPath();g.arc(X(p[0]),Y(p[1]),3,0,7);g.fill();}});});
 document.getElementById('l'+id.slice(1)).innerHTML=series.map(s=>'<span><i style="background:'+css(s.color)+'"></i>'+s.name+'</span>').join('')+(opt.lines||[]).map(l=>'<span><i style="background:'+css('--bad')+'"></i>'+l.name+'</span>').join('');
}
const PH=['방 락 대기','몬스터','투사체 등','스냅샷','받는 사람 나누기','송신 준비','WSASend'],PC=['--g','--b','--e','--c','--d','--a','--f'];
function stack(id,rows,xfmt){
 const cv=document.getElementById(id),dpr=window.devicePixelRatio||1,W=cv.clientWidth,H=cv.clientHeight;
 cv.width=W*dpr;cv.height=H*dpr;const g=cv.getContext('2d');g.scale(dpr,dpr);g.clearRect(0,0,W,H);
 const L=44,R=10,T=8,B=22,pw=W-L-R,ph=H-T-B;
 const tot=rows.map(r=>r[1].reduce((a,b)=>a+b,0)),y1=Math.max(0.01,...tot)*1.1;
 const xs=rows.map(r=>r[0]),pad=xs.length>1?(Math.max(...xs)-Math.min(...xs))/(xs.length-1)/2:1,x0=xs.length?Math.min(...xs)-pad:0,x1=xs.length?Math.max(...xs)+pad:1;
 const X=x=>L+(x1>x0?(x-x0)/(x1-x0):0.5)*pw,Y=y=>T+ph-(y/y1)*ph;
 g.strokeStyle=css('--line');g.fillStyle=css('--dim');g.font='11px system-ui';g.lineWidth=1;
 for(let i=0;i<=4;i++){const y=y1*i/4,py=Y(y);g.beginPath();g.moveTo(L,py);g.lineTo(W-R,py);g.stroke();g.fillText(y>=10?y.toFixed(1):y.toFixed(2),4,py+4);}
 for(let i=0;i<=5;i++){const x=x0+(x1-x0)*i/5;g.fillText(xfmt(x),X(x)-10,H-6);}
 if(rows.length){
  const bw=Math.max(2,Math.min(40,pw/rows.length*0.7));
  rows.forEach(r=>{let acc=0;r[1].forEach((v,i)=>{const yb=Y(acc),yt=Y(acc+v);g.fillStyle=css(PC[i]);g.fillRect(X(r[0])-bw/2,yt,bw,Math.max(0,yb-yt));acc+=v;});});
 }
 document.getElementById('l'+id.slice(1)).innerHTML=PH.map((n,i)=>'<span><i style="background:'+css(PC[i])+'"></i>'+n+'</span>').join('');
}
function render(d){
 document.getElementById('title').textContent=d.title;document.getElementById('phase').textContent=d.phase;
 const P=d.points,last=P[P.length-1]||{};const col=i=>P.map(p=>[p[0],p[i]]);
 const lp=P.length?P[P.length-1]:null;
 document.getElementById('c-ingame').textContent=lp?lp[4]:'-';
 document.getElementById('c-held').textContent=d.held>0?d.held+' 명':'-';
 document.getElementById('c-tick').textContent=lp&&lp[12]?lp[14].toFixed(1)+' ms':'-';
 document.getElementById('c-lat').textContent=lp&&lp[9]>=0?lp[9].toFixed(0)+' ms':'-';
 const v=document.getElementById('c-verdict');v.textContent=d.verdict||'진행 중';v.className='v '+(d.bad?'bad':'');
 chart('g-clients',[{name:'게임 중',color:'--a',data:col(4)},{name:'목표',color:'--dim',data:col(2)}],{xfmt:x=>x.toFixed(0)+'s'});
 const srv=P.filter(p=>p[12]);
 chart('g-tick',[{name:'평균',color:'--a',data:srv.map(p=>[p[0],p[13]])},{name:'p99',color:'--b',data:srv.map(p=>[p[0],p[14]])}],{lines:[{y:16.7,name:'틱 예산 16.7 ms'}],xfmt:x=>x.toFixed(0)+'s'});
 chart('g-snap',[{name:'평균',color:'--c',data:col(6)}],{lines:[{y:25,name:'기준 25'}],xfmt:x=>x.toFixed(0)+'s'});
 chart('g-lat',[{name:'p50',color:'--a',data:col(8)},{name:'p99',color:'--b',data:col(9)}],{lines:[{y:150,name:'기준 p99 150'}],xfmt:x=>x.toFixed(0)+'s'});
 chart('g-kb',[{name:'봇이 받은 양',color:'--c',data:col(7)},{name:'서버가 보낸 양',color:'--d',data:srv.map(p=>[p[0],p[17]])}],{xfmt:x=>x.toFixed(0)+'s'});
 chart('g-bot',[{name:'봇 루프 p99',color:'--d',data:col(11)}],{lines:[{y:5,name:'5 ms'}],xfmt:x=>x.toFixed(0)+'s'});
 const S=d.steps;
 ['g-scale','g-pstep'].forEach(id=>document.getElementById(id).parentElement.style.display=S.length?'':'none');
 document.querySelector('.tbl').style.display=S.length?'':'none';
 stack('g-pstep',S.filter(s=>s.phases).map(s=>[s.target,s.phases]),x=>x.toFixed(0)+'명');
 const mem=P.filter(p=>p[20]>=0);
 document.getElementById('c-mem').style.display=mem.length?'':'none';document.getElementById('c-hnd').style.display=mem.length?'':'none';
 if(mem.length){chart('g-mem',[{name:'private',color:'--b',data:mem.map(p=>[p[0],p[20]])},{name:'working set',color:'--a',data:mem.map(p=>[p[0],p[21]])}],{xfmt:x=>x.toFixed(0)+'s'});
  chart('g-hnd',[{name:'핸들',color:'--d',data:mem.map(p=>[p[0],p[22]])},{name:'재접속 / 10',color:'--c',data:P.map(p=>[p[0],p[23]/10])},{name:'로비 60초 초과 봇',color:'--f',data:P.map(p=>[p[0],p[24]])}],{xfmt:x=>x.toFixed(0)+'s'});}
 stack('g-ptime',P.filter(p=>p[19]).map(p=>[p[0],p[19]]),x=>x.toFixed(0)+'s');
 chart('g-scale',[{name:'서버 틱 p99',color:'--b',data:S.filter(s=>s.hasServer).map(s=>[s.target,s.tickP99])},{name:'입력 지연 p99 / 10',color:'--a',data:S.map(s=>[s.target,s.lat99/10])}],{dots:true,lines:[{y:16.7,name:'틱 예산'}],xfmt:x=>x.toFixed(0)+'명'});
 let h='<tr><th>인원</th><th>게임 중</th><th>끊김</th><th>스냅샷/s 평균 (최저)</th><th>간격 p99</th><th>지연 p50 / p99</th><th>서버 틱 평균 / p99 / 최대</th><th>예산 초과 틱</th><th>서버 송신 KB/s</th><th>봇 루프 p99</th><th class="l">판정</th></tr>';
 S.forEach(s=>{h+='<tr><td>'+s.target+'</td><td>'+s.reached+'</td><td>'+s.dropped+'</td><td>'+s.rateAvg.toFixed(1)+' ('+s.rateMin.toFixed(1)+')</td><td>'+s.gap99.toFixed(0)+'</td><td>'+s.lat50.toFixed(0)+' / '+s.lat99.toFixed(0)+'</td><td>'+(s.hasServer?s.tickAvg.toFixed(2)+' / '+s.tickP99.toFixed(2)+' / '+s.tickMax.toFixed(2):'-')+'</td><td>'+(s.hasServer?s.overrunPct.toFixed(2)+'%':'-')+'</td><td>'+(s.hasServer?s.kbOut.toFixed(0):'-')+'</td><td'+(s.loop99>5?' class="bad"':'')+'>'+s.loop99.toFixed(1)+'</td><td class="l '+(s.verdict?'bad':'ok')+'">'+(s.verdict||'ok')+'</td></tr>';});
 document.getElementById('steps').innerHTML=h;
}
async function poll(){try{const r=await fetch('/data',{cache:'no-store'});render(await r.json());}catch(e){}setTimeout(poll,1000);}
if(window.STATIC_DATA)render(window.STATIC_DATA);else poll();
window.addEventListener('resize',()=>{if(window.STATIC_DATA)render(window.STATIC_DATA);});
</script></body></html>)HTML";
        std::string page = kPage;
        const std::string mark = "__DATA__";
        const size_t at = page.find(mark);
        if (at != std::string::npos)
            page.replace(at, mark.size(), data_script);
        return page;
    }

    std::mutex m_;
    std::vector<Point> points_;
    std::vector<Step> steps_;
    std::string phase_ = "starting", verdict_;
    int held_ = 0, current_ = 0;
    bool bad_ = false;
    socket_t listen_ = kInvalidSocket;
    std::atomic<bool> running_{false};
    std::thread thread_;
};
} // namespace dash
