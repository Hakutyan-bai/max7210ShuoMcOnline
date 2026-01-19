/*
  minecraft_monitor.ino
  ESP8266 + MAX7219 (MD_Parola) 实现 Minecraft 服务器在线人数检测
  - 检测到玩家增加 -> 播放 Player+1 并显示
  - 检测到玩家减少 -> 播放 Player-1 并显示
  - 常规显示 "online X"

  依赖库：MD_Parola, MD_MAX72XX, SPI
  请先在 Arduino IDE 中安装这些库。

  配置：修改 WIFI_SSID, WIFI_PASS, SERVER_HOST
  MAX_CS_PIN 为连接到 MAX7219 的 CS 引脚（使用硬件 SPI）
  BUZZER_PIN 为蜂鸣器输出引脚
*/

#include <ESP8266WiFi.h>
#include <WiFiClient.h>
#include <SPI.h>
#include <MD_Parola.h>
#include <MD_MAX72xx.h>

// ======= 用户配置 ========
const char* WIFI_SSID = "CMCC-ATXH";
const char* WIFI_PASS = "AAAA1111@@";
const char* SERVER_HOST = "192.168.1.3"; // Minecraft 服务器地址或 IP
const uint16_t SERVER_PORT = 25565;

// Minecraft 协议版本（根据服务器返回的 protocol 字段调整，1.20.1 = 763）
const int PROTOCOL_VERSION = 763;

// MAX7219 硬件配置
#define HARDWARE_TYPE MD_MAX72XX::FC16_HW
// 你实际接线为：DIN->D7 (MOSI), CS->D6, CLK->D5 (SCK)
const uint8_t MAX_CS_PIN = D6; // CS 引脚，已设为 D6
const uint8_t MAX_DEVICES = 4; // 点阵模块数量（每个 8x8）

MD_Parola P = MD_Parola(HARDWARE_TYPE, MAX_CS_PIN, MAX_DEVICES);

// 使用点阵动画替代蜂鸣器提示（已移除蜂鸣器引脚配置）

// 其它设置
const unsigned long POLL_INTERVAL = 7000; // 毫秒，轮询间隔

int lastCount = -1;
unsigned long lastPoll = 0;

// ---- VarInt 帮助函数（Minecraft 协议用） ----
void writeVarIntToBuf(uint8_t *buf, int &pos, int value) {
  while (true) {
    if ((value & ~0x7F) == 0) {
      buf[pos++] = value;
      return;
    }
    buf[pos++] = (value & 0x7F) | 0x80;
    value >>= 7;
  }
}

void writeStringToBuf(uint8_t *buf, int &pos, const String &s) {
  writeVarIntToBuf(buf, pos, s.length());
  for (size_t i = 0; i < s.length(); ++i) buf[pos++] = s[i];
}

int readVarInt(WiFiClient &client) {
  int numRead = 0;
  int result = 0;
  uint8_t read;
  unsigned long start = millis();
  while (true) {
    while (!client.available()) {
      if (millis() - start > 3000) return -1; // 等待超时
      delay(1);
    }
    read = client.read();
    int value = (read & 0x7F);
    result |= (value << (7 * numRead));
    numRead++;
    if (numRead > 5) return -1;
    if ((read & 0x80) == 0) break;
  }
  return result;
}

// 解析 JSON 字符串中 players.online 的值（简单字符串查找）
int parseOnlineFromJson(const String &json) {
  int idx = json.indexOf("\"online\":");
  if (idx < 0) return -1;
  idx += 9; // 跳过 "online":
  while (idx < (int)json.length() && (json[idx] == ' ' || json[idx] == '\\t')) idx++;
  long val = 0;
  bool found = false;
  while (idx < (int)json.length() && isDigit(json[idx])) {
    found = true;
    val = val * 10 + (json[idx] - '0');
    idx++;
  }
  return found ? (int)val : -1;
}

// 向服务器发送握手和请求，返回在线人数，失败返回 -1
int queryMinecraftOnline(const char *host, uint16_t port) {
  WiFiClient client;
  if (!client.connect(host, port)) {
    Serial.println("ERR: connect failed");
    return -1;
  }
  Serial.println("DBG: connect ok");
  client.setTimeout(3000);

  // 构造 handshake 包
  uint8_t buf[300];
  int pos = 0;
  writeVarIntToBuf(buf, pos, 0x00); // packet id握手 (0x00)
  writeVarIntToBuf(buf, pos, PROTOCOL_VERSION); // protocol version (可按需修改)
  writeStringToBuf(buf, pos, String(host));
  buf[pos++] = (uint8_t)((port >> 8) & 0xFF);
  buf[pos++] = (uint8_t)(port & 0xFF);
  writeVarIntToBuf(buf, pos, 1); // next state = status(1)

  // 发送长度前缀
  // 先计算长度的 VarInt
  uint8_t lenBuf[5];
  int lenPos = 0;
  writeVarIntToBuf(lenBuf, lenPos, pos);
  client.write(lenBuf, lenPos);
  client.write(buf, pos);
  Serial.println("DBG: handshake sent");

  // 发送请求包（id 0x00，空）
  uint8_t reqLen = 1;
  client.write((uint8_t)reqLen);
  client.write((uint8_t)0x00);
  Serial.println("DBG: status request sent");

  // 读取响应长度 VarInt
  // 由于 WiFiClient 不支持 peek 读取 VarInt 较复杂，这里逐字节读取
  int packetLen = readVarInt(client);
  Serial.print("DBG: packetLen="); Serial.println(packetLen);
  if (packetLen <= 0) { client.stop(); Serial.println("ERR: bad packetLen"); return -1; }
  int packetId = readVarInt(client);
  Serial.print("DBG: packetId="); Serial.println(packetId);
  if (packetId < 0) { client.stop(); Serial.println("ERR: bad packetId"); return -1; }

  // 接下来是字符串的长度 VarInt
  int strLen = readVarInt(client);
  Serial.print("DBG: strLen="); Serial.println(strLen);
  if (strLen <= 0) { client.stop(); Serial.println("ERR: bad strLen"); return -1; }

  String json = "";
  int toRead = strLen;
  while (toRead > 0) {
    while (client.available() == 0) { delay(1); }
    int c = client.read();
    json += (char)c;
    toRead--;
  }

  Serial.print("DBG: json="); Serial.println(json);
  client.stop();
  int online = parseOnlineFromJson(json);
  if (online < 0) Serial.println("ERR: parse failed");
  return online;
}

// 显示并播放加入/离开提示
void showPlayerChange(int delta, int count) {
  if (delta > 0) {
    P.displayClear();
    P.displayText("On+1", PA_CENTER, 75, 0, PA_PRINT);
    // 动画效果：短暂闪烁强度变化
    for (int i = 0; i < 3; ++i) {
      P.setIntensity(2 + i * 3);
      unsigned long t = millis();
      while (millis() - t < 150) { P.displayAnimate(); delay(1); }
    }
    P.setIntensity(5);
  } else {
    P.displayClear();
    P.displayText("On-1", PA_CENTER, 75, 0, PA_PRINT);
    for (int i = 0; i < 3; ++i) {
      P.setIntensity(5 - i * 2);
      unsigned long t = millis();
      while (millis() - t < 150) { P.displayAnimate(); delay(1); }
    }
    P.setIntensity(5);
  }

  // 等待短暂播放完毕
  unsigned long start = millis();
  while (millis() - start < 300) { P.displayAnimate(); delay(1); }

  // 显示在线人数
  P.displayClear();
  String s = "on: ";
  s += String(count);
  P.displayText(s.c_str(), PA_CENTER, 50, 0, PA_SCROLL_LEFT);
  unsigned long showStart = millis();
  while (millis() - showStart < 2500) { P.displayAnimate(); delay(1); }
}

void setup() {
  Serial.begin(115200);
  // 蜂鸣器已移除，使用点阵动画提示

  P.begin();
  P.setIntensity(5);
  P.displayClear();

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(200);
  }

  if (WiFi.status() == WL_CONNECTED) {
    P.displayText("WiFi OK", PA_CENTER, 50, 0, PA_PRINT);
    unsigned long t = millis();
    while (millis() - t < 1000) { P.displayAnimate(); }
  } else {
    P.displayText("WiFi Fail", PA_CENTER, 50, 0, PA_PRINT);
  }

  lastPoll = 0;
}

void loop() {
  P.displayAnimate();

  if (millis() - lastPoll < POLL_INTERVAL) return;
  lastPoll = millis();

  int online = queryMinecraftOnline(SERVER_HOST, SERVER_PORT);
  if (online < 0) {
    P.displayClear();
    P.displayText("srv err", PA_CENTER, 50, 0, PA_PRINT);
    unsigned long t = millis();
    while (millis() - t < 1000) { P.displayAnimate(); }
    return;
  }

  if (lastCount < 0) {
    // 初始显示
    lastCount = online;
    P.displayClear();
    String s = "on: "; s += String(online);
    P.displayText(s.c_str(), PA_CENTER, 50, 0, PA_SCROLL_LEFT);
    unsigned long st = millis();
    while (millis() - st < 2000) { P.displayAnimate(); }
    return;
  }

  if (online > lastCount) {
    showPlayerChange(online - lastCount, online);
  } else if (online < lastCount) {
    showPlayerChange(online - lastCount, online);
  } else {
    // 人数不变，短暂显示数字
    P.displayClear();
    String s = "on: "; s += String(online);
    P.displayText(s.c_str(), PA_CENTER, 50, 0, PA_PRINT);
    unsigned long st = millis();
    while (millis() - st < 800) { P.displayAnimate(); }
  }

  lastCount = online;
}
