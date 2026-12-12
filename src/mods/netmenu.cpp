// Options > Mod Settings (the title / pause Options ring menu, flash\option\id500_PC): the network settings,
// updates, Ambient Occlusion and Bounce Light (ssgi.cpp), Language (language.cpp), saved to xlive_steamworks.json.
//
// Our script (flash/netmenu.as, added to the menu's Flash like the create-match rows) puts a sixth
// entry under the game's five and runs its panel itself. It talks to us through the menu's
// ExternalInterface calls. Every Flash screen receives those in uPlanetFlash::vf17 (DX11 FUN_00f4b1a0,
// DX9 FUN_00f3b470; thiscall(screen, movie, name, args, count), args = Scaleform values of 12 bytes:
// +4 type (3 number, a float at +8; 4 string)); "evnt" calls go on to the screen's vf23 (or vf24 for
// a few sound events). Ours are first numbers the game never sends:
//   990, 0            the panel was built: send the texts
//   991, row, step    left / right on a row
// We answer by calling the script's _root.lp2NetSet(share, receive, speed, update, distance, graphics, language) through the menu's Flash
// call (the one rules.cpp uses for its rows). The script's texts are MsgOption messages 401-427,
// which NetMenuPatchMessages adds to every language of the message file (packages.cpp, with the
// map names).

#include "mods/lp2.h"
#include "mods/flash/netmenu.h"
#include "mods/flash/titlever.h"
#include "mods/parts.h"
#include "mods/ssgi.h"

#include "api/xlive.h"
#include "core/config.h"
#include "core/log.h"
#include "core/net.h"
#include "core/update.h"

#include <windows.h>

#include <algorithm>
#include <string>
#include <vector>

namespace xls::mods {

namespace {

struct FlashArg {
	uint8_t flag;
	uint32_t type; // 3 number (float), 4 string
	const char* text;
};

typedef bool(__attribute__((thiscall)) * FlashCallFn)(uint8_t* menu, int zero, const char* name, const FlashArg* args, int count);
typedef void(__attribute__((thiscall)) * FlashCallbackFn)(uint8_t* screen, void* movie, void* name, const uint8_t* args, uint32_t count);

struct NetMenuVas {
	uint32_t callback;  // every Flash screen's ExternalInterface receiver (uPlanetFlash::vf17)
	uint32_t flashCall;  // a menu's Flash call: thiscall(menu, 0, name, args, count)
};
const NetMenuVas kNetMenuVas[kBuildCount] = {
	{0xf4b1a0, 0xf4a390}, // DX11
	{0xf3b470, 0xf3a660}, // DX9
	{0xf4b600, 0xf4a7f0}, // DX11 1.1
	{0xf3b540, 0xf3a730}, // DX9 1.1
};
// sub esp,0x18; push ebx; push ebp; push esi; mov esi,ecx
const uint8_t kCallbackPrologue[] = {0x83, 0xec, 0x18, 0x53, 0x55, 0x56, 0x8b, 0xf1};

const int kEventHello = 990;
const int kEventStep = 991;

// Upload Speed values, KB/s per peer (0 = auto: Steam between 1 and 16 MB/s, net.cpp)
const uint32_t kRates[] = {0, 256, 512, 1024, 2048, 4096, 8192, 16384};
const char* const kRateNames[] = {"", // Auto: the script shows its own (translated) word
                                   "256 KB/s", "512 KB/s", "1 MB/s", "2 MB/s", "4 MB/s", "8 MB/s", "16 MB/s"};
const int kRateCount = (int)(sizeof(kRates) / sizeof(kRates[0]));

FlashCallbackFn g_callbackOriginal = nullptr;
FlashCallFn g_flashCall = nullptr;

int RateIndex(uint32_t kb)
{
	int best = 0;
	for (int i = 0; i < kRateCount; i++) {
		if (kRates[i] == kb) {
			return i;
		}
		if (kRates[i] <= kb) {
			best = i; // a hand-set rate between ours shows as the next lower one
		}
	}
	return best;
}

// The Receive Custom Parts row: 0 Off, 1 Lore-Accurate, 2 Lore-Adjacent, 3 All.
int ReceiveIndex(const Config& c)
{
	return !c.partsReceive ? 0 : c.partsReceiveLore >= 2 ? 1 : c.partsReceiveLore == 1 ? 2 : 3;
}

void Push(uint8_t* screen)
{
	const Config& c = Cfg();
	const char* const distances[] = {"0", "1", "2", "3"};
	const char graphics[3] = {SsgiAvailable() ? (char)('0' + c.ambientOcclusion) : 'x', c.bounceLight ? '1' : '0', 0};
	FlashArg args[7] = {{0, 4, c.partsShare ? "1" : "0"}, {0, 4, distances[ReceiveIndex(c)]}, {0, 4, kRateNames[RateIndex(c.sendRateKBytes)]},
	                    {0, 4, c.updateAuto ? "1" : "0"}, {0, 4, distances[c.lobbyDistanceFilter & 3]},
	                    {0, 4, graphics}, {0, 4, LanguageName()}};
	if (!g_flashCall || !g_flashCall(screen, 0, "lp2NetSet", args, 7)) {
		XLS_LOG_WARN("mods: network menu: the Options Flash has no lp2NetSet (entry not added).");
	}
}

void Step(int row, int step)
{
	const Config& c = Cfg();
	if (row == 7) {
		LanguageStep(step);
		return;
	}
	if (row == 5 || row == 6) {
		if (!SsgiAvailable()) {
			return;
		}
		int ao = c.ambientOcclusion;
		bool gi = c.bounceLight;
		if (row == 5) {
			ao = (ao + 3 + (step < 0 ? -1 : 1)) % 3;
		}
		else {
			gi = !gi;
		}
		ConfigSetGraphics(ao, gi);
		SsgiSet(ao, gi);
		return;
	}
	bool share = c.partsShare, update = c.updateAuto;
	int receive = ReceiveIndex(c);
	uint32_t rate = c.sendRateKBytes;
	int distance = c.lobbyDistanceFilter & 3;
	if (row == 0) {
		share = !share;
	}
	else if (row == 1) {
		receive = (receive + 4 + (step < 0 ? -1 : 1)) % 4;
	}
	else if (row == 2) {
		rate = kRates[(RateIndex(rate) + kRateCount + (step < 0 ? -1 : 1)) % kRateCount];
	}
	else if (row == 3) {
		update = !update; // update.cpp reads it at the next start
	}
	else if (row == 4) {
		distance = (distance + 4 + (step < 0 ? -1 : 1)) % 4; // ELobbyDistanceFilter: close, default (region), far, worldwide; the next search uses it
	}
	else {
		return;
	}
	int lore = receive == 1 ? 2 : receive == 2 ? 1 : 0;
	bool partsChanged = share != c.partsShare || (receive != 0) != c.partsReceive || lore != c.partsReceiveLore;
	bool rateChanged = rate != c.sendRateKBytes;
	ConfigSetNetwork(share, receive != 0, lore, rate, update, distance);
	if (partsChanged) {
		PartsNetworkChanged();
	}
	if (rateChanged) {
		NetApplySendRate();
	}
}

// Our MsgOption messages (the script's lp2NetEnglish has the same order): the entry, the three row
// labels, Auto, the help lines of the entry and the rows, then the Update Automatically row's label
// and help line, then the Matchmaking Distance row's label, its four values and help line. Per language block of the message file: 0 Japanese, 1 English, 2 French, 3 Spanish, 4 German, 5 Italian, 6 Korean, 10 Russian,
// 11 Polish; the rest (the game's unused Czech, Hungarian, Slovak) get English.
// The Receive row's three values other than Off follow, then Ambient Occlusion, Low, High, Bounce Light, "DirectX 11 only"
// and the two rows' help lines, then the Language row's label and help line (language.cpp).
const uint32_t kMsgBase = 401; // the file's message count: ours follow the game's
const int kMsgCount = 29;
struct NetTexts {
	uint32_t language;
	const char* text[kMsgCount];
};
const NetTexts kTexts[] = {
	{1, {"MOD SETTINGS", "Share Custom Parts", "Receive Custom Parts", "Upload Speed", "Auto",
	     "Online play, updates and extra graphics.",
	     "Let other players download and see your custom parts.",
	     "Which of other players' custom parts to download and show. Any others show a stock set of their faction.",
	     "Upload speed to each player for custom parts and maps. Lower it on a slow connection.",
	     "Update Automatically", "Download and install new versions of the mod when the game starts.",
	     "Matchmaking Distance", "Close", "Region", "Far", "Worldwide",
	     "How far away to look for online games. Nearer games usually connect better; Worldwide finds the most.",
	     "Lore-Accurate", "Lore-Adjacent", "All",
	     "Ambient Occlusion", "Low", "High", "Bounce Light", "DirectX 11 only",
	     "Soft shadows where surfaces meet. Uses the graphics card.",
	     "Light and colour reflected between nearby surfaces. Needs Ambient Occlusion on.",
	     "Language", "The game's text language. Changes when the game next starts."}},
	{0, {"MOD設定", "カスタムパーツを共有", "カスタムパーツを受信", "アップロード速度", "自動",
	     "オンライン、アップデート、追加グラフィックの設定です。",
	     "他のプレイヤーがあなたのカスタムパーツをダウンロードして表示できます。",
	     "ダウンロードして表示する他のプレイヤーのカスタムパーツを選びます。それ以外はその勢力の標準セットで表示します。",
	     "カスタムパーツとマップを各プレイヤーへ送る速度です。回線が遅い場合は下げてください。",
	     "自動アップデート", "ゲーム起動時にMODの新しいバージョンをダウンロードしてインストールします。",
	     "マッチング範囲", "近距離", "地域", "遠距離", "全世界",
	     "オンラインゲームを探す範囲です。近いほど通信が安定しやすく、全世界が最も多く見つかります。",
	     "世界観に忠実", "世界観に近い", "すべて",
	     "アンビエントオクルージョン", "低", "高", "反射光", "DirectX 11のみ",
	     "面が接する部分に柔らかい影を加えます。GPUに負荷がかかります。",
	     "近くの面同士で反射する光と色です。アンビエントオクルージョンが必要です。",
	     "言語", "ゲームの表示言語です。次回の起動から変更されます。"}},
	{2, {"RÉGLAGES DU MOD", "Partager mes pièces", "Recevoir les pièces", "Vitesse d'envoi", "Auto",
	     "Jeu en ligne, mises à jour et options graphiques.",
	     "Permet aux autres joueurs de télécharger et de voir vos pièces personnalisées.",
	     "Pièces des autres joueurs à télécharger et afficher. Les autres affichent une tenue de base de leur faction.",
	     "Vitesse d'envoi vers chaque joueur pour les pièces et les cartes. Réduisez-la si votre connexion est lente.",
	     "Mise à jour auto", "Télécharge et installe les nouvelles versions du mod au lancement du jeu.",
	     "Distance de recherche", "Proche", "Région", "Loin", "Monde entier",
	     "Jusqu'où chercher des parties en ligne. Les parties proches se connectent mieux ; Monde entier en trouve le plus.",
	     "Fidèles au lore", "Proches du lore", "Toutes",
	     "Occlusion ambiante", "Faible", "Élevée", "Lumière réfléchie", "DirectX 11 seulement",
	     "Ombres douces là où les surfaces se touchent. Sollicite la carte graphique.",
	     "Lumière et couleur renvoyées entre surfaces proches. Nécessite l'occlusion ambiante.",
	     "Langue", "Langue des textes du jeu. Prend effet au prochain lancement."}},
	{3, {"AJUSTES DEL MOD", "Compartir mis piezas", "Recibir piezas", "Velocidad de subida", "Auto",
	     "Juego en línea, actualizaciones y gráficos adicionales.",
	     "Permite que otros jugadores descarguen y vean tus piezas personalizadas.",
	     "Qué piezas de otros jugadores descargar y mostrar. Las demás muestran un equipo básico de su facción.",
	     "Velocidad de subida a cada jugador para piezas y mapas. Redúcela si tu conexión es lenta.",
	     "Actualizar automáticamente", "Descarga e instala las nuevas versiones del mod al iniciar el juego.",
	     "Distancia de búsqueda", "Cerca", "Región", "Lejos", "Todo el mundo",
	     "Hasta dónde buscar partidas en línea. Las cercanas suelen conectar mejor; Todo el mundo encuentra más.",
	     "Fieles al lore", "Cercanas al lore", "Todas",
	     "Oclusión ambiental", "Baja", "Alta", "Luz reflejada", "Solo DirectX 11",
	     "Sombras suaves donde se juntan las superficies. Usa la tarjeta gráfica.",
	     "Luz y color reflejados entre superficies cercanas. Requiere la oclusión ambiental.",
	     "Idioma", "Idioma de los textos del juego. Se aplica al volver a iniciar el juego."}},
	{4, {"MOD-OPTIONEN", "Eigene Teile teilen", "Fremde Teile empfangen", "Upload-Tempo", "Auto",
	     "Online-Spiel, Updates und zusätzliche Grafik.",
	     "Andere Spieler können deine eigenen Teile herunterladen und sehen.",
	     "Welche Teile anderer Spieler geladen und gezeigt werden. Alle anderen zeigen ein Standard-Set ihrer Fraktion.",
	     "Upload-Tempo pro Spieler für Teile und Karten. Bei langsamer Verbindung verringern.",
	     "Automatisch aktualisieren", "Lädt neue Versionen der Mod beim Spielstart herunter und installiert sie.",
	     "Suchentfernung", "Nah", "Region", "Weit", "Weltweit",
	     "Wie weit nach Online-Spielen gesucht wird. Nähere Spiele verbinden meist besser; Weltweit findet die meisten.",
	     "Lore-getreu", "Lore-nah", "Alle",
	     "Umgebungsverdeckung", "Niedrig", "Hoch", "Reflektiertes Licht", "Nur DirectX 11",
	     "Weiche Schatten, wo Flächen aufeinandertreffen. Belastet die Grafikkarte.",
	     "Licht und Farbe zwischen nahen Flächen. Benötigt die Umgebungsverdeckung.",
	     "Sprache", "Textsprache des Spiels. Gilt ab dem nächsten Spielstart."}},
	{5, {"OPZIONI MOD", "Condividi le mie parti", "Ricevi parti", "Velocità di upload", "Auto",
	     "Gioco online, aggiornamenti e grafica aggiuntiva.",
	     "Consente agli altri giocatori di scaricare e vedere le tue parti personalizzate.",
	     "Quali parti degli altri giocatori scaricare e mostrare. Le altre mostrano un set base della loro fazione.",
	     "Velocità di upload verso ogni giocatore per parti e mappe. Riducila con una connessione lenta.",
	     "Aggiornamento automatico", "Scarica e installa le nuove versioni della mod all'avvio del gioco.",
	     "Distanza di ricerca", "Vicino", "Regione", "Lontano", "Tutto il mondo",
	     "Quanto lontano cercare partite online. Quelle vicine si collegano meglio; Tutto il mondo ne trova di più.",
	     "Fedeli alla lore", "Vicine alla lore", "Tutte",
	     "Occlusione ambientale", "Bassa", "Alta", "Luce riflessa", "Solo DirectX 11",
	     "Ombre morbide dove le superfici si toccano. Usa la scheda grafica.",
	     "Luce e colore riflessi tra superfici vicine. Richiede l'occlusione ambientale.",
	     "Lingua", "Lingua dei testi del gioco. Si applica al prossimo avvio."}},
	{6, {"모드 설정", "커스텀 파츠 공유", "커스텀 파츠 수신", "업로드 속도", "자동",
	     "온라인 플레이, 업데이트, 추가 그래픽을 설정합니다.",
	     "다른 플레이어가 당신의 커스텀 파츠를 다운로드하고 볼 수 있습니다.",
	     "다운로드하여 표시할 다른 플레이어의 커스텀 파츠를 선택합니다. 그 외에는 해당 진영의 기본 세트로 표시됩니다.",
	     "커스텀 파츠와 맵을 각 플레이어에게 보내는 속도입니다. 연결이 느리면 낮추십시오.",
	     "자동 업데이트", "게임 시작 시 모드의 새 버전을 다운로드하여 설치합니다.",
	     "매치메이킹 범위", "가까움", "지역", "멀리", "전 세계",
	     "온라인 게임을 찾을 범위입니다. 가까울수록 연결이 좋고, 전 세계는 가장 많이 찾습니다.",
	     "설정에 충실", "설정에 가까움", "전체",
	     "앰비언트 오클루전", "낮음", "높음", "반사광", "DirectX 11 전용",
	     "면이 맞닿는 곳에 부드러운 그림자를 더합니다. 그래픽 카드를 사용합니다.",
	     "가까운 면 사이에 반사되는 빛과 색입니다. 앰비언트 오클루전이 필요합니다.",
	     "언어", "게임의 텍스트 언어입니다. 다음 실행부터 적용됩니다."}},
	{10, {"НАСТРОЙКИ МОДА", "Делиться деталями", "Получать детали", "Скорость отдачи", "Авто",
	      "Сетевая игра, обновления и дополнительная графика.",
	      "Другие игроки смогут скачивать и видеть ваши детали.",
	      "Какие детали других игроков скачивать и показывать. Остальные заменяются стандартным набором их фракции.",
	      "Скорость отдачи деталей и карт каждому игроку. Уменьшите при медленном соединении.",
	      "Автообновление", "Загружать и устанавливать новые версии мода при запуске игры.",
	     "Дальность поиска", "Близко", "Регион", "Далеко", "Весь мир",
	      "Как далеко искать сетевые игры. Ближние обычно соединяются лучше; «Весь мир» находит больше всего.",
	      "По лору", "Близко к лору", "Все",
	     "Затенение", "Низкое", "Высокое", "Отражённый свет", "Только DirectX 11",
	     "Мягкие тени в местах стыка поверхностей. Нагружает видеокарту.",
	     "Свет и цвет, отражённые между близкими поверхностями. Нужно затенение.",
	     "Язык", "Язык текста игры. Меняется при следующем запуске."}},
	{11, {"USTAWIENIA MODA", "Udostępniaj części", "Odbieraj części", "Prędkość wysyłania", "Auto",
	      "Gra online, aktualizacje i dodatkowa grafika.",
	      "Inni gracze mogą pobierać i widzieć twoje własne części.",
	      "Które części innych graczy pobierać i pokazywać. Pozostałe zastępuje standardowy zestaw ich frakcji.",
	      "Prędkość wysyłania części i map do każdego gracza. Zmniejsz przy wolnym łączu.",
	      "Aktualizuj automatycznie", "Pobiera i instaluje nowe wersje moda przy uruchomieniu gry.",
	     "Zasięg wyszukiwania", "Blisko", "Region", "Daleko", "Cały świat",
	      "Jak daleko szukać gier online. Bliższe zwykle łączą się lepiej; Cały świat znajduje najwięcej.",
	      "Zgodne z lore", "Bliskie lore", "Wszystkie",
	     "Okluzja otoczenia", "Niska", "Wysoka", "Światło odbite", "Tylko DirectX 11",
	     "Miękkie cienie na styku powierzchni. Obciąża kartę graficzną.",
	     "Światło i kolor odbite między bliskimi powierzchniami. Wymaga okluzji otoczenia.",
	     "Język", "Język tekstów gry. Zmiana od następnego uruchomienia."}},
};

uint32_t Read32(const std::vector<uint8_t>& f, size_t at)
{
	return f[at] | f[at + 1] << 8 | f[at + 2] << 16 | (uint32_t)f[at + 3] << 24;
}

void Write32(std::vector<uint8_t>* out, uint32_t v)
{
	for (int i = 0; i < 4; i++) {
		out->push_back((uint8_t)(v >> (i * 8)));
	}
}

bool Number(const uint8_t* arg, int* out)
{
	if (*(const uint32_t*)(arg + 4) != 3) {
		return false;
	}
	*out = (int)*(const float*)(arg + 8);
	return true;
}

void __attribute__((thiscall)) FlashCallback(uint8_t* screen, void* movie, void* name, const uint8_t* args, uint32_t count)
{
	int event = 0;
	if (args && count >= 2 && Number(args, &event) && (event == 992 || event == 993)) {
		int value = 0;
		Number(args + 12, &value);
		BotMatchEvent(screen, event, value);
		return;
	}
	if (args && count >= 1 && Number(args, &event) && (event == kEventHello || event == kEventStep)) {
		if (event == kEventHello) {
			XLS_LOG_INFO("mods: network menu: entry added, sending its texts.");
		}
		int row = 0, step = 0;
		if (event == kEventStep && (count < 3 || !Number(args + 12, &row) || !Number(args + 24, &step))) {
			return;
		}
		if (event == kEventStep) {
			Step(row, step);
		}
		Push(screen);
		return;
	}
	g_callbackOriginal(screen, movie, name, args, count);
}

}

bool NetMenuPatchFlash(std::vector<uint8_t>* gfx)
{
	return FlashAddRootScript(gfx, std::vector<uint8_t>(std::begin(kNetMenuScript), std::end(kNetMenuScript)), "Network entry");
}

// The main menu (flash\mainmenu\id010_360) shows the mod build: flash/titlever.as, its placeholder string
// overwritten in place (same length, space padded).
bool TitlePatchFlash(std::vector<uint8_t>* gfx)
{
	std::vector<uint8_t> script(std::begin(kTitleVerScript), std::end(kTitleVerScript));
	static const char kMark[] = "@@LP2BUILD@@";
	auto at = std::search(script.begin(), script.end(), kMark, kMark + sizeof(kMark) - 1);
	if (at == script.end()) {
		return false;
	}
	size_t room = std::find(at, script.end(), 0) - at;
	std::string tag = ReleaseTag();
	std::string text = "Recolonised " + (tag.empty() ? std::string("dev build") : tag) + ", built " + LinkStamp();
	text.resize(room, ' ');
	std::copy(text.begin(), text.end(), at);
	return FlashAddRootScript(gfx, script, "build stamp");
}

// rFlashMessage: 'MES\0', u32 version, u32 name length, name + '\0', then per language: u32 language,
// u32 count, count x (u32 length, UTF-8, '\0'). Ours are appended to blocks of exactly kMsgBase
// messages (or replace ours in a file already patched).
bool NetMenuPatchMessages(std::vector<uint8_t>* file)
{
	const std::vector<uint8_t>& f = *file;
	if (f.size() < 12 || memcmp(f.data(), "MES\0", 4) != 0) {
		return false;
	}
	size_t at = 12 + (size_t)Read32(f, 8) + 1;
	std::vector<uint8_t> out(f.begin(), f.begin() + at);
	while (at + 8 <= f.size()) {
		uint32_t language = Read32(f, at), count = Read32(f, at + 4);
		if (count < kMsgBase || count > kMsgBase + kMsgCount) {
			return false; // not the message file we know
		}
		const NetTexts* texts = &kTexts[0];
		for (const NetTexts& t : kTexts) {
			if (t.language == language) {
				texts = &t;
			}
		}
		Write32(&out, language);
		Write32(&out, kMsgBase + kMsgCount);
		at += 8;
		for (uint32_t i = 0; i < kMsgBase; i++) {
			if (at + 4 > f.size() || at + 4 + Read32(f, at) + 1 > f.size()) {
				return false;
			}
			size_t length = Read32(f, at);
			out.insert(out.end(), f.begin() + at, f.begin() + at + 4 + length + 1);
			at += 4 + length + 1;
		}
		for (uint32_t i = kMsgBase; i < count; i++) { // ours from an earlier run: replaced
			if (at + 4 > f.size() || at + 4 + Read32(f, at) + 1 > f.size()) {
				return false;
			}
			at += 4 + Read32(f, at) + 1;
		}
		for (int i = 0; i < kMsgCount; i++) {
			size_t length = strlen(texts->text[i]);
			Write32(&out, (uint32_t)length);
			out.insert(out.end(), texts->text[i], texts->text[i] + length);
			out.push_back(0);
		}
	}
	if (at != f.size() || out == f) {
		return false;
	}
	file->swap(out);
	return true;
}

void NetMenuInstall(unsigned char* base)
{
	for (const NetMenuVas& vas : kNetMenuVas) {
		if (GameBuild() >= 0 && &vas - kNetMenuVas != GameBuild()) {
			continue;
		}
		uint8_t* call = base + (vas.callback - 0x400000);
		if (memcmp(call, kCallbackPrologue, sizeof(kCallbackPrologue)) != 0) {
			continue;
		}
		g_flashCall = (FlashCallFn)(base + (vas.flashCall - 0x400000));
		g_callbackOriginal = (FlashCallbackFn)Detour(call, kCallbackPrologue, sizeof(kCallbackPrologue), (void*)&FlashCallback);
		if (g_callbackOriginal) {
			XLS_LOG_INFO("mods: network menu: Flash calls hooked at 0x%08X.", vas.callback);
			return;
		}
	}
	XLS_LOG_WARN("mods: network menu: Options code not recognised, no Mod Settings entry.");
}

}
