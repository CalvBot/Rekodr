// Included by tests.cpp, after rekodr.cpp and the shared helpers above the include: the automatic markers (automarks.cpp).

// A Counter-Strike 2 state as the game sends it, cut down to what cs2_marks reads.
static i32 cs2_feed(Cs2Seen *s, const char *watched, const char *map_phase, const char *round_phase, const char *win,
                    i32 kills, i32 deaths, i32 round_kills, i32 ct, i32 t, AutoMark *out,
                    u32 events = AM_GAMES[AMG_CS2].events & ~(AM_RAID_START | AM_RAID_END))
{
    char body[2048];
    snprintf(body, sizeof body,
             "{\"provider\":{\"name\":\"Counter-Strike 2\",\"appid\":730,\"steamid\":\"7656\"},"
             "\"map\":{\"name\":\"de_dust2\",\"phase\":\"%s\",\"team_ct\":{\"score\":%d},\"team_t\":{\"score\":%d}},"
             "\"round\":{\"phase\":\"%s\"%s%s%s},"
             "\"player\":{\"steamid\":\"%s\",\"team\":\"CT\",\"state\":{\"health\":100,\"round_kills\":%d},"
             "\"match_stats\":{\"kills\":%d,\"assists\":0,\"deaths\":%d}},"
             "\"auth\":{\"token\":\"x\"}}",
             map_phase, ct, t, round_phase, win[0] ? ",\"win_team\":\"" : "", win, win[0] ? "\"" : "", watched,
             round_kills, kills, deaths);
    return cs2_marks(s, events, body, (i64)strlen(body), out, 8);
}

TEST(test_automarks)
{
    AutoMark m[16];
    Cs2Seen s = {};
    T(cs2_feed(&s, "7656", "live", "live", "", 3, 1, 0, 0, 0, m) == 0); // the first state only says where it is
    T(cs2_feed(&s, "7656", "live", "live", "", 4, 1, 1, 0, 0, m) == 1 && m[0].colour == 4 && !strcmp(m[0].note, "Kill"));
    T(cs2_feed(&s, "7656", "live", "live", "", 5, 1, 2, 0, 0, m) == 1 && !strcmp(m[0].note, "Double kill"));
    T(cs2_feed(&s, "7656", "live", "live", "", 5, 2, 2, 0, 0, m) == 1 && m[0].colour == 1 && !strcmp(m[0].note, "Death"));
    T(cs2_feed(&s, "7657", "live", "live", "", 9, 0, 3, 0, 0, m) == 0); // watching a teammate: nothing
    T(cs2_feed(&s, "7656", "live", "over", "CT", 5, 2, 2, 1, 0, m) == 1 && m[0].colour == 3 && !strcmp(m[0].note, "Round won"));
    T(cs2_feed(&s, "7656", "live", "over", "CT", 5, 2, 2, 1, 0, m) == 0); // the same round again
    T(cs2_feed(&s, "7656", "live", "live", "", 5, 2, 0, 1, 0, m) == 0);
    T(cs2_feed(&s, "7656", "live", "over", "T", 5, 2, 0, 1, 1, m) == 0); // the other team's round
    T(cs2_feed(&s, "7656", "gameover", "over", "CT", 5, 2, 0, 13, 9, m) == 1 && !strcmp(m[0].note, "Match won"));
    Cs2Seen w = {};
    T(cs2_feed(&w, "7656", "warmup", "live", "", 0, 0, 0, 0, 0, m) == 0);
    T(cs2_feed(&w, "7656", "warmup", "live", "", 2, 1, 2, 0, 0, m) == 0); // warmup kills don't count
    T(cs2_marks(&w, AM_GAMES[AMG_CS2].events, "{\"provider\":{\"steamid\":\"7656\"}}", 33, m, 8) == 0 && !w.have); // in the menus
    // A match is a band: from the first live state to gameover, or to leaving for the menus
    const u32 all = AM_GAMES[AMG_CS2].events;
    Cs2Seen mb = {};
    T(cs2_feed(&mb, "7656", "warmup", "live", "", 0, 0, 0, 0, 0, m, all) == 0);
    T(cs2_feed(&mb, "7656", "live", "freezetime", "", 0, 0, 0, 0, 0, m, all) == 1 && m[0].event == AM_RAID_START &&
      !strcmp(m[0].note, "Match start (Dust II)") && !strcmp(m[0].detail, "map=Dust II;span=match"));
    T(cs2_feed(&mb, "7656", "live", "live", "", 1, 0, 1, 0, 0, m, all) == 1 && !strcmp(m[0].note, "Kill"));
    T(cs2_feed(&mb, "7657", "live", "live", "", 1, 0, 1, 0, 0, m, all) == 0); // watching a teammate doesn't end it
    T(cs2_feed(&mb, "7656", "gameover", "over", "T", 1, 0, 0, 3, 13, m, all) == 1 && m[0].event == AM_RAID_END &&
      !strcmp(m[0].detail, "span_end=match"));
    T(cs2_feed(&mb, "7656", "gameover", "over", "T", 1, 0, 0, 3, 13, m, all) == 0);
    T(cs2_marks(&mb, all, "{\"provider\":{\"steamid\":\"7656\"}}", 33, m, 8) == 0); // ended already
    Cs2Seen lv = {};
    T(cs2_feed(&lv, "7656", "live", "live", "", 0, 0, 0, 0, 0, m, all) == 1 && m[0].event == AM_RAID_START); // joined mid-match
    T(cs2_feed(&lv, "7656", "live", "live", "", 0, 0, 0, 0, 0, m, all) == 0);
    T(cs2_marks(&lv, all, "{\"provider\":{\"steamid\":\"7656\"}}", 33, m, 8) == 1 && m[0].event == AM_RAID_END &&
      !strcmp(m[0].note, "Match end") && !lv.in_match); // left
    T(cs2_marks(&lv, all, "{\"provider\":{\"steamid\":\"7656\"}}", 33, m, 8) == 0);
    T(cs2_feed(&lv, "7656", "live", "live", "", 0, 0, 0, 0, 0, m, all) == 1 && m[0].event == AM_RAID_START); // and again
    T(cs2_feed(&mb, "7656", "live", "live", "", 0, 0, 0, 0, 0, m, all) == 1 && cs2_feed(&mb, "7656", "live", "live", "", 0, 0, 0, 0, 0, m, all) == 0);
    { // on to another map: the match ends there, and the new map's starts, named by its file when it isn't listed
        char body[256];
        snprintf(body, sizeof body, "{\"provider\":{\"steamid\":\"7656\"},\"map\":{\"name\":\"de_cbble_v2\",\"phase\":\"live\"},"
                                    "\"player\":{\"steamid\":\"7656\"}}");
        T(cs2_marks(&mb, all, body, (i64)strlen(body), m, 8) == 2 && m[0].event == AM_RAID_END && m[1].event == AM_RAID_START &&
          !strcmp(m[1].note, "Match start (de_cbble_v2)"));
    }
    // Only some events: multi-kills alone skip plain kills; kills alone mark a double as a Kill; no deaths, no rounds
    Cs2Seen e = {};
    T(cs2_feed(&e, "7656", "live", "live", "", 0, 0, 0, 0, 0, m, AM_MULTI) == 0);
    T(cs2_feed(&e, "7656", "live", "live", "", 1, 0, 1, 0, 0, m, AM_MULTI) == 0);
    T(cs2_feed(&e, "7656", "live", "live", "", 2, 0, 2, 0, 0, m, AM_MULTI) == 1 && !strcmp(m[0].note, "Double kill"));
    T(cs2_feed(&e, "7656", "live", "live", "", 3, 1, 3, 0, 0, m, AM_KILL) == 1 && !strcmp(m[0].note, "Kill"));
    T(cs2_feed(&e, "7656", "live", "over", "CT", 3, 1, 3, 1, 0, m, AM_WIN) == 0);
    T(cs2_feed(&e, "7656", "live", "live", "", 3, 1, 0, 1, 0, m, AM_ROUND) == 0);
    T(cs2_feed(&e, "7656", "gameover", "over", "CT", 3, 1, 0, 13, 0, m, AM_ROUND) == 1 && !strcmp(m[0].note, "Round won"));

    // Headshots, the weapon, MVPs and the bomb, from a fuller state; a kill each, however many one state brings
    auto cs2 = [](Cs2Seen *s, const char *team, i32 kills, i32 assists, i32 mvps, i32 score, i32 rk, i32 rhs, i32 health,
                  const char *weapons, const char *bomb, AutoMark *out,
                  u32 events = AM_GAMES[AMG_CS2].events & ~(AM_RAID_START | AM_RAID_END)) {
        char body[2048];
        snprintf(body, sizeof body,
                 "{\"provider\":{\"appid\":730,\"steamid\":\"7656\"},\"map\":{\"name\":\"de_inferno\",\"phase\":\"live\"},"
                 "\"round\":{\"phase\":\"live\"%s%s%s},"
                 "\"player\":{\"steamid\":\"7656\",\"team\":\"%s\",\"state\":{\"health\":%d,\"round_kills\":%d,\"round_killhs\":%d},"
                 "\"weapons\":{%s},\"match_stats\":{\"kills\":%d,\"assists\":%d,\"deaths\":0,\"mvps\":%d,\"score\":%d}},"
                 "\"previously\":{\"player\":{\"match_stats\":{\"kills\":0}}}}",
                 bomb[0] ? ",\"bomb\":\"" : "", bomb, bomb[0] ? "\"" : "", team, health, rk, rhs, weapons, kills, assists, mvps, score);
        return cs2_marks(s, events, body, (i64)strlen(body), out, 16);
    };
    const char *ak = "\"weapon_0\":{\"name\":\"weapon_knife\",\"state\":\"holstered\"},\"weapon_1\":{\"name\":\"weapon_ak47\",\"state\":\"active\"}";
    const char *ak_c4 = "\"weapon_0\":{\"name\":\"weapon_ak47\",\"state\":\"holstered\"},\"weapon_1\":{\"name\":\"weapon_c4\",\"state\":\"active\"}";
    char dv[64];
    Cs2Seen h = {};
    T(cs2(&h, "T", 5, 0, 0, 10, 0, 0, 100, ak, "", m) == 0);
    T(cs2(&h, "T", 7, 0, 0, 14, 2, 1, 100, ak, "", m) == 2 && !strcmp(m[0].note, "Kill") && !strcmp(m[1].note, "Double kill"));
    T(marker_detail_get(m[0].detail, "weapon", dv, sizeof dv) && !strcmp(dv, "ak47") && !marker_detail_get(m[0].detail, "area", dv, sizeof dv));
    T(marker_detail_get(m[1].detail, "area", dv, sizeof dv) && !strcmp(dv, "head"));
    Cs2Seen h2 = {};
    T(cs2(&h2, "T", 0, 0, 0, 0, 0, 0, 100, ak, "", m) == 0);
    T(cs2(&h2, "T", 1, 0, 0, 2, 1, 1, 100, ak, "", m) == 1 && !strcmp(m[0].note, "Headshot"));
    T(cs2(&h2, "T", 2, 0, 0, 4, 2, 2, 100, ak, "", m, AM_HEADSHOT) == 1 && !strcmp(m[0].note, "Headshot")); // no multi tick
    T(cs2(&h2, "T", 3, 0, 0, 6, 3, 2, 100, ak, "", m, AM_HEADSHOT) == 0); // not a headshot, no kill tick
    T(cs2(&h2, "T", 3, 0, 1, 6, 3, 2, 100, ak, "", m) == 1 && m[0].colour == 3 && !strcmp(m[0].note, "MVP"));
    // A partial state leaves its match_stats out: nothing changes
    const char *part = "{\"provider\":{\"steamid\":\"7656\"},\"map\":{\"name\":\"de_inferno\",\"phase\":\"live\"},"
                       "\"player\":{\"steamid\":\"7656\",\"state\":{\"health\":90}}}";
    T(cs2_marks(&h2, AM_KILL, part, (i64)strlen(part), m, 16) == 0 && h2.kills == 3 && h2.mvps == 1);
    T(cs2(&h2, "T", 4, 0, 1, 8, 4, 2, 100, ak, "", m) == 1 && !strcmp(m[0].note, "Quad kill"));
    // The bomb: planted as the player stops carrying it; a teammate's plant isn't theirs
    Cs2Seen bp = {};
    T(cs2(&bp, "T", 0, 0, 0, 0, 0, 0, 100, ak_c4, "", m) == 0);
    T(cs2(&bp, "T", 0, 0, 0, 0, 0, 0, 100, ak, "planted", m) == 1 && m[0].colour == 5 && !strcmp(m[0].note, "Bomb planted"));
    T(cs2(&bp, "T", 0, 0, 0, 0, 0, 0, 100, ak, "planted", m) == 0);
    Cs2Seen bp2 = {};
    T(cs2(&bp2, "T", 0, 0, 0, 0, 0, 0, 100, ak, "", m) == 0);
    T(cs2(&bp2, "T", 0, 0, 0, 0, 0, 0, 100, ak, "planted", m) == 0);
    // Defused by the player: a live CT whose score went up without a kill; not when someone else defuses
    Cs2Seen d = {};
    T(cs2(&d, "CT", 1, 0, 0, 2, 0, 0, 40, ak, "planted", m) == 0);
    T(cs2(&d, "CT", 1, 0, 0, 2, 0, 0, 40, ak, "defused", m) == 0);
    Cs2Seen d2 = {};
    T(cs2(&d2, "CT", 1, 0, 0, 2, 0, 0, 40, ak, "planted", m) == 0);
    T(cs2(&d2, "CT", 1, 0, 0, 4, 0, 0, 40, ak, "defused", m) == 1 && !strcmp(m[0].note, "Bomb defused"));
    T(cs2(&d2, "CT", 1, 0, 0, 4, 0, 0, 40, ak, "defused", m, AM_KILL) == 0);

    LolSeen l = {};
    str_set(l.me, "Sam#EUW");
    const char *start = "{\"Events\":[{\"EventID\":0,\"EventName\":\"GameStart\",\"EventTime\":0.02}]}";
    T(lol_marks(&l, AM_GAMES[AMG_LOL].events, start, (i64)strlen(start), m, 16) == 0 && l.have && l.last_id == 0);
    const char *more =
        "{\"Events\":[{\"EventID\":0,\"EventName\":\"GameStart\",\"EventTime\":0.02},"
        "{\"EventID\":1,\"EventName\":\"ChampionKill\",\"EventTime\":300.1,\"VictimName\":\"Other\",\"KillerName\":\"Sam\",\"Assisters\":[\"A\",\"B\"]},"
        "{\"EventID\":2,\"EventName\":\"ChampionKill\",\"EventTime\":302.5,\"VictimName\":\"Third\",\"KillerName\":\"sam\",\"Assisters\":[]},"
        "{\"EventID\":3,\"EventName\":\"Multikill\",\"EventTime\":302.5,\"KillerName\":\"Sam\",\"KillStreak\":2},"
        "{\"EventID\":4,\"EventName\":\"ChampionKill\",\"EventTime\":400,\"VictimName\":\"Sam#EUW\",\"KillerName\":\"Other\",\"Assisters\":[]},"
        "{\"EventID\":5,\"EventName\":\"ChampionKill\",\"EventTime\":401,\"VictimName\":\"Samuel\",\"KillerName\":\"Other\",\"Assisters\":[]}]}";
    i32 n = lol_marks(&l, AM_GAMES[AMG_LOL].events, more, (i64)strlen(more), m, 16);
    T(n == 4 && !strcmp(m[0].note, "Kill") && !m[1].amend && m[2].amend && !strcmp(m[2].note, "Double kill") &&
      m[3].colour == 1 && !strcmp(m[3].note, "Death"));
    T(lol_marks(&l, AM_GAMES[AMG_LOL].events, more, (i64)strlen(more), m, 16) == 0 && l.last_id == 5); // nothing new
    const char *end = "{\"Events\":[{\"EventID\":6,\"EventName\":\"GameEnd\",\"EventTime\":1500,\"Result\":\"Win\"}]}";
    T(lol_marks(&l, AM_GAMES[AMG_LOL].events, end, (i64)strlen(end), m, 16) == 1 && m[0].colour == 3 && !strcmp(m[0].note, "Win"));
    T(lol_marks(&l, AM_GAMES[AMG_LOL].events, start, (i64)strlen(start), m, 16) == 0 && l.last_id == 0); // a new match
    LolSeen lm = {};
    str_set(lm.me, "Sam#EUW");
    lol_marks(&lm, AM_MULTI, start, (i64)strlen(start), m, 16);
    T(lol_marks(&lm, AM_MULTI, more, (i64)strlen(more), m, 16) == 1 && !m[0].amend && !strcmp(m[0].note, "Double kill"));
    const char *obj =
        "{\"Events\":[{\"EventID\":6,\"EventName\":\"DragonKill\",\"EventTime\":600,\"DragonType\":\"Fire\",\"Stolen\":\"False\",\"KillerName\":\"Sam\",\"Assisters\":[]},"
        "{\"EventID\":7,\"EventName\":\"TurretKilled\",\"EventTime\":610,\"TurretKilled\":\"Turret_T2_L_03_A\",\"KillerName\":\"Minion_T100L0S0N0001\",\"Assisters\":[]},"
        "{\"EventID\":8,\"EventName\":\"BaronKill\",\"EventTime\":1300,\"Stolen\":\"False\",\"KillerName\":\"Sam\",\"Assisters\":[]}]}";
    LolSeen lo = lm;
    T(lol_marks(&lo, AM_GAMES[AMG_LOL].events, obj, (i64)strlen(obj), m, 16) == 2 && m[0].colour == 5 && !strcmp(m[0].note, "Dragon") &&
      !strcmp(m[1].note, "Baron"));
    lo = lm;
    T(lol_marks(&lo, AM_GAMES[AMG_LOL].events & ~AM_OBJECTIVE, obj, (i64)strlen(obj), m, 16) == 0);
    // Saved as words; words a game doesn't have are dropped
    T(am_events_parse("kill, death,round,bogus", AM_GAMES[AMG_LOL].events) == (AM_KILL | AM_DEATH) && am_events_parse("", AM_GAMES[AMG_CS2].events) == 0);
    char words[96];
    am_events_text(AM_KILL | AM_WIN, words, sizeof words);
    T(!strcmp(words, "kill,win") && am_events_parse(words, AM_GAMES[AMG_CS2].events) == (AM_KILL | AM_WIN));

    // The real Rekodr listens on 29771; a test copy on a port of its own, never that one
    T(am_gsi_port_for(0) == 29771);
    for (u32 h = 1; h < 5000; h += 7) {
        u16 port = am_gsi_port_for(h);
        T(port != 29771 && port >= 29800 && port < 30800);
    }
    T(test_home_hash() && am_gsi_port() == am_gsi_port_for(test_home_hash()) && am_gsi_port() != 29771);

    char cfg[2048], uri[64];
    snprintf(uri, sizeof uri, "\"uri\"       \"http://127.0.0.1:%u/\"", am_gsi_port());
    gsi_cfg_text(AM_GSI[0], "abc123", cfg, sizeof cfg);
    T(strstr(cfg, uri) && strstr(cfg, "\"token\" \"abc123\"") && strstr(cfg, "\"player_match_stats\" \"1\"") && strstr(cfg, "\"player_weapons\" \"1\"") && strstr(cfg, "\"heartbeat\" \"5.0\"") &&
      !strcmp(cfg + strlen(cfg) - 8, "    }\n}\n"));
    gsi_cfg_text(AM_GSI[1], "abc123", cfg, sizeof cfg);
    T(AM_GSI[1].game == AMG_DOTA2 && strstr(cfg, "\"player\" \"1\"") && !strstr(cfg, "\"round\""));

    // Dota 2: the player's own kills, deaths and assists, and a won match; a spectated match has no player kills
    auto dota = [](DotaSeen *s, const char *match, const char *state, i32 k, i32 d, i32 a, const char *win, AutoMark *out,
                   u32 events = AM_GAMES[AMG_DOTA2].events) {
        char body[512];
        snprintf(body, sizeof body, "{\"provider\":{\"appid\":570},\"map\":{\"matchid\":\"%s\",\"game_state\":\"%s\","
                 "\"win_team\":\"%s\"},\"player\":{\"team_name\":\"radiant\",\"kills\":%d,\"deaths\":%d,\"assists\":%d}}",
                 match, state, win, k, d, a);
        return dota_marks(s, events, body, (i64)strlen(body), out, 8);
    };
    DotaSeen ds = {};
    const char *live = "DOTA_GAMERULES_STATE_GAME_IN_PROGRESS";
    T(dota(&ds, "77", live, 0, 0, 0, "none", m) == 0 && ds.have);
    T(dota(&ds, "77", live, 1, 0, 1, "none", m) == 2 && !strcmp(m[0].note, "Kill") && m[0].colour == 4 && !strcmp(m[1].note, "Assist"));
    T(dota(&ds, "77", live, 1, 1, 1, "none", m) == 1 && !strcmp(m[0].note, "Death") && m[0].colour == 1);
    T(dota(&ds, "77", "DOTA_GAMERULES_STATE_POST_GAME", 1, 1, 1, "radiant", m) == 1 && !strcmp(m[0].note, "Win") && m[0].colour == 3);
    T(dota(&ds, "77", "DOTA_GAMERULES_STATE_POST_GAME", 1, 1, 1, "radiant", m) == 0); // said once
    T(dota(&ds, "78", live, 5, 5, 5, "none", m) == 0); // a new match only says where it is up to
    T(dota(&ds, "78", live, 6, 5, 5, "none", m, AM_DEATH) == 0);
    const char *watch = "{\"provider\":{\"appid\":570},\"map\":{\"matchid\":\"9\"},\"player\":{\"team2\":{}}}";
    T(dota_marks(&ds, AM_GAMES[AMG_DOTA2].events, watch, (i64)strlen(watch), m, 8) == 0 && !ds.have);
    T(am_events_parse("assist", AM_GAMES[AMG_DOTA2].events) == AM_ASSIST && am_events_parse("assist", AM_GAMES[AMG_CS2].events) == 0);

    // Minecraft's latest.log
    u32 mce = AM_GAMES[AMG_MINECRAFT].events;
    McSeen mc = {};
    {   // The player's name from the head of a log found late
        wchar_t mtemp[MAX_PATH], mlog[MAX_PATH];
        GetTempPathW(MAX_PATH, mtemp);
        swprintf(mlog, MAX_PATH, L"%srekodr-tests-mc-%lu.log", mtemp, GetCurrentProcessId());
        const char *head = "[11:59:58] [main/INFO]: Loading\n[11:59:59] [Render thread/INFO]: Setting user: Time_Tu\r\n[12:00:00] x\n";
        HANDLE f = CreateFileW(mlog, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
        DWORD put = 0; WriteFile(f, head, (DWORD)strlen(head), &put, 0); CloseHandle(f);
        McSeen hs = {};
        mc_me_from_head(mlog, &hs);
        T(!strcmp(hs.me, "Time_Tu"));
        DeleteFileW(mlog);
        McSeen none = {};
        mc_me_from_head(mlog, &none);
        T(!none.me[0]);
    }
    T(mc_line(&mc, mce, "[12:00:00] [Render thread/INFO]: Setting user: Steve", true, m, 8) == 0 && !strcmp(mc.me, "Steve"));
    T(mc_line(&mc, mce, "[12:00:01] [Render thread/INFO]: [System] [CHAT] Steve was slain by Zombie", true, m, 8) == 0);
    T(mc_line(&mc, mce, "[12:00:02] [Render thread/INFO]: [System] [CHAT] Steve was slain by Zombie", false, m, 8) == 1 &&
      !strcmp(m[0].note, "Death") && m[0].colour == 1 && !strcmp(m[0].detail, "killer=Zombie"));
    // The death message's killer and weapon, or its cause; a killer that may be a player is left out, a kill never
    // names who died
    T(mc_line(&mc, mce, "[12:00:02] [Render thread/INFO]: [System] [CHAT] Steve was slain by Alex using [Diamond Sword]", false, m, 8) == 1 &&
      !strcmp(m[0].detail, "weapon=Diamond Sword"));
    T(mc_line(&mc, mce, "[12:00:02] [Render thread/INFO]: [System] [CHAT] Steve was shot by Skeleton", false, m, 8) == 1 &&
      !strcmp(m[0].detail, "killer=Skeleton"));
    T(mc_line(&mc, mce, "[12:00:02] [Render thread/INFO]: [System] [CHAT] Steve was slain by Cave Spider", false, m, 8) == 1 &&
      !strcmp(m[0].detail, "killer=Cave Spider"));
    T(mc_line(&mc, mce, "[12:00:02] [Render thread/INFO]: [System] [CHAT] Steve was blown up by Notch_99", false, m, 8) == 1 &&
      !m[0].detail[0]);
    T(mc_line(&mc, mce, "[12:00:02] [Render thread/INFO]: [System] [CHAT] Steve drowned whilst trying to escape Drowned", false, m, 8) == 1 &&
      !strcmp(m[0].detail, "killer=Drowned"));
    T(mc_line(&mc, mce, "[12:00:02] [Render thread/INFO]: [System] [CHAT] Steve fell from a high place", false, m, 8) == 1 &&
      !strcmp(m[0].detail, "cause=fell from a high place"));
    T(mc_line(&mc, mce, "[12:00:02] [Render thread/INFO]: [System] [CHAT] Steve was killed by Witch using magic", false, m, 8) == 1 &&
      !strcmp(m[0].detail, "killer=Witch;weapon=magic"));
    T(mc_line(&mc, mce, "[12:00:03] [Render thread/INFO]: [System] [CHAT] Steve has made the advancement [Stone Age]", false, m, 8) == 1 &&
      !strcmp(m[0].note, "Stone Age") && m[0].colour == 6);
    T(mc_line(&mc, mce, "[12:00:04] [Render thread/INFO]: [System] [CHAT] Alex has made the advancement [Stone Age]", false, m, 8) == 0);
    T(mc_line(&mc, mce, "[12:00:05] [Render thread/INFO]: [System] [CHAT] Alex was shot by Steve", false, m, 8) == 1 && !strcmp(m[0].note, "Kill") &&
      !m[0].detail[0]);
    T(mc_line(&mc, mce, "[12:00:05] [Render thread/INFO]: [System] [CHAT] Alex was slain by Steve using [Netherite Sword]", false, m, 8) == 1 &&
      !strcmp(m[0].detail, "weapon=Netherite Sword") && evi_weapon_class("Netherite Sword") == EVI_MELEE);
    T(mc_line(&mc, mce, "[12:00:06] [Render thread/INFO]: [System] [CHAT] Alex was shot by Steven", false, m, 8) == 0);
    T(mc_line(&mc, mce, "[12:00:07] [Render thread/INFO]: [System] [CHAT] <Alex> Steve was slain by me", false, m, 8) == 0);
    T(mc_line(&mc, AM_KILL, "[12:00:08] [Render thread/INFO]: [System] [CHAT] Steve drowned", false, m, 8) == 0);

    // Path of Exile's Client.txt
    u32 poee = AM_GAMES[AMG_POE].events;
    PoeSeen poe = {};
    T(poe_line(&poe, poee, "2026/11/26 12:00:00 1 abc [INFO Client 1] : Grub (Marauder) is now level 4", true, m, 8) == 0 &&
      !strcmp(poe.me, "Grub"));
    T(poe_line(&poe, poee, "2026/11/26 12:00:01 1 abc [INFO Client 1] : Grub (Marauder) is now level 5", false, m, 8) == 1 &&
      !strcmp(m[0].note, "Level 5"));
    T(poe_line(&poe, poee, "2026/11/26 12:00:02 1 abc [INFO Client 1] : Grub has been slain.", false, m, 8) == 1 && !strcmp(m[0].note, "Death"));
    T(poe_line(&poe, poee, "2026/11/26 12:00:03 1 abc [INFO Client 1] : Grubby has been slain.", false, m, 8) == 0);
    T(poe_line(&poe, poee, "2026/11/26 12:00:04 1 abc [INFO Client 1] : #Grub: has been slain.", false, m, 8) == 0);

    // Team Fortress 2's console.log
    u32 tfe = AM_GAMES[AMG_TF2].events;
    Tf2Seen tf = {};
    str_set(tf.me, "Pyro Main");
    T(tf2_line(&tf, tfe, "Pyro Main killed Scout Guy with flamethrower.", false, m, 8) == 1 && !strcmp(m[0].note, "Kill"));
    T(!strcmp(m[0].detail, "weapon=flamethrower"));
    T(tf2_line(&tf, tfe, "Pyro Main killed Scout Guy with sniperrifle. (crit)", false, m, 8) == 1 &&
      !strcmp(m[0].detail, "weapon=sniperrifle"));
    T(tf2_line(&tf, tfe, "Scout Guy killed Pyro Main with scattergun.", false, m, 8) == 1 && !strcmp(m[0].note, "Death") &&
      !strcmp(m[0].detail, "weapon=scattergun"));
    T(tf2_line(&tf, tfe, "Pyro Main suicided.", false, m, 8) == 1 && !strcmp(m[0].note, "Death"));
    T(tf2_line(&tf, tfe, "Scout Guy killed Pyro Mainer with scattergun.", false, m, 8) == 0);
    T(tf2_line(&tf, tfe, "Pyro Main killed Scout Guy with flamethrower.", true, m, 8) == 0);

    // F1 25: only the player's car's events, of packet format 2025
    u32 f1e = AM_GAMES[AMG_F1_25].events;
    auto f1 = [&](const char *code, u8 a, u8 b, u8 c, AutoMark *out, u32 ev) {
        u8 p[45] = {};
        p[0] = 2025 & 255, p[1] = 2025 >> 8, p[6] = 3, p[27] = 7;
        memcpy(p + 29, code, 4);
        p[33] = a, p[34] = b, p[35] = c;
        return f1_packet(ev, p, sizeof p, out, 8);
    };
    T(f1("FTLP", 7, 0, 0, m, f1e) == 1 && !strcmp(m[0].note, "Fastest lap") && m[0].colour == 6);
    T(f1("FTLP", 3, 0, 0, m, f1e) == 0);
    T(f1("OVTK", 7, 2, 0, m, f1e) == 1 && !strcmp(m[0].note, "Overtake"));
    T(f1("OVTK", 2, 7, 0, m, f1e) == 0); // overtaken
    T(f1("COLL", 1, 7, 0, m, f1e) == 1 && !strcmp(m[0].note, "Contact"));
    T(f1("PENA", 4, 0, 7, m, f1e) == 1 && !strcmp(m[0].note, "Penalty"));
    T(f1("PENA", 5, 0, 7, m, f1e) == 0); // a warning
    T(f1("RCWN", 7, 0, 0, m, f1e) == 1 && !strcmp(m[0].note, "Race won"));
    T(f1("RCWN", 7, 0, 0, m, f1e & ~AM_WIN) == 0);
    {
        u8 p[45] = {};
        p[0] = 2024 & 255, p[1] = 2024 >> 8, p[6] = 3, p[27] = 7;
        memcpy(p + 29, "RCWN", 4);
        p[33] = 7;
        T(f1_packet(f1e, p, sizeof p, m, 8) == 0); // another year's format
    }

    // iRacing: a telemetry file with one buffer and five vars, and a YAML session list
    {
        static u8 ir[8192];
        memset(ir, 0, sizeof ir);
        auto put = [&](i64 at, i32 v) { memcpy(ir + at, &v, 4); };
        const char *yaml = "SessionInfo:\n Sessions:\n - SessionNum: 0\n   SessionType: Practice\n - SessionNum: 1\n   SessionType: Race\n";
        put(4, 1), put(16, (i32)strlen(yaml)), put(20, 7000), memcpy(ir + 7000, yaml, strlen(yaml));
        const char *names[] = {"SessionNum", "SessionUniqueID", "PlayerCarMyIncidentCount", "SessionState", "PlayerCarPosition", "LapBestLapTime"};
        put(24, 6), put(28, 200), put(32, 1), put(48, 5), put(52, 4000);
        for (i32 i = 0; i < 6; i++) {
            put(200 + i * 144, i == 5 ? 4 : 2), put(204 + i * 144, i * 4);
            strcpy((char *)ir + 216 + i * 144, names[i]);
        }
        auto var = [&](i32 i, i32 v) { put(4000 + i * 4, v); };
        auto lap = [&](f32 v) { memcpy(ir + 4000 + 20, &v, 4); };
        u32 ire = AM_GAMES[AMG_IRACING].events;
        IrSeen is = {};
        var(0, 1), var(1, 9), var(2, 0), var(3, 4), var(4, 3), lap(0);
        T(ir_marks(&is, ire, ir, sizeof ir, m, 8) == 0 && is.have);
        lap(92.5f);
        T(ir_marks(&is, ire, ir, sizeof ir, m, 8) == 0); // the first timed lap
        var(2, 4), lap(91.f);
        T(ir_marks(&is, ire, ir, sizeof ir, m, 8) == 2 && !strcmp(m[0].note, "Incident 4x") && !strcmp(m[1].note, "Best lap"));
        lap(93.f);
        T(ir_marks(&is, ire, ir, sizeof ir, m, 8) == 0 && is.best == 91.f);
        var(3, 5), var(4, 1);
        T(ir_marks(&is, ire, ir, sizeof ir, m, 8) == 1 && !strcmp(m[0].note, "Race won"));
        T(ir_marks(&is, ire, ir, sizeof ir, m, 8) == 0); // said once
        var(0, 0), var(3, 4);
        T(ir_marks(&is, ire, ir, sizeof ir, m, 8) == 0 && is.session == 0 && !is.won_said); // another session
        var(3, 5);
        T(ir_marks(&is, ire, ir, sizeof ir, m, 8) == 0); // first in practice
        put(4, 0);
        T(ir_marks(&is, ire, ir, sizeof ir, m, 8) == 0 && !is.have); // the sim closed
    }

    // Assetto Corsa Competizione: a better best lap, and places gained in a race only
    {
        u8 g[256] = {};
        auto put = [&](i64 at, i32 v) { memcpy(g + at, &v, 4); };
        u32 acce = AM_GAMES[AMG_ACC].events;
        AccSeen as = {};
        put(4, 2), put(8, 2), put(132, 0), put(136, 6), put(148, 2147483647);
        T(acc_marks(&as, acce, g, sizeof g, m, 8) == 0 && as.have);
        put(136, 4);
        T(acc_marks(&as, acce, g, sizeof g, m, 8) == 1 && !strcmp(m[0].note, "Up to P4") && m[0].colour == 4);
        put(136, 5), put(132, 1), put(148, 101000);
        T(acc_marks(&as, acce, g, sizeof g, m, 8) == 0);
        put(132, 2), put(148, 100500);
        T(acc_marks(&as, acce, g, sizeof g, m, 8) == 1 && !strcmp(m[0].note, "Best lap"));
        put(4, 3), put(136, 1);
        T(acc_marks(&as, acce, g, sizeof g, m, 8) == 0 && as.position == 5); // paused: as it was
        put(4, 2), put(8, 0), put(136, 1);
        T(acc_marks(&as, acce, g, sizeof g, m, 8) == 0); // another session
        put(136, 0);
        T(acc_marks(&as, acce, g, sizeof g, m, 8) == 0); // practice: no places
    }

    // Rocket League: the Stats API's stream, split into its messages, and what they mark
    {
        static RlSeen rs;
        tzero(rs);
        u32 rle = AM_GAMES[AMG_ROCKET_LEAGUE].events;
        AutoMark rm[8];
        i32 got = 0, msgs = 0;
        auto feed = [&](const char *text) {
            rl_feed(&rs, text, (i32)strlen(text), [&](const char *msg, i64 len) {
                msgs++;
                got += rl_message(&rs, rle, msg, len, rm + got, 8 - got);
            });
        };
        // Data as a string, the way the game sends it, and two messages in one read
        feed("{\"Event\":\"UpdateState\",\"Data\":\"{\\\"Game\\\":{\\\"bHasTarget\\\":true,\\\"Target\\\":{\\\"Name\\\":\\\"Me {1}\\\","
             "\\\"Shortcut\\\":3,\\\"TeamNum\\\":1}}}\"}{\"Event\":\"StatfeedEvent\",\"Data\":\"{\\\"EventName\\\":\\\"Goal\\\","
             "\\\"Type\\\":\\\"Goal\\\",\\\"MainTarget\\\":{\\\"Name\\\":\\\"Me {1}\\\",\\\"TeamNum\\\":1}}\"}");
        T(msgs == 2 && !strcmp(rs.me, "Me {1}") && rs.team == 1);
        T(got == 1 && rm[0].colour == 4 && !strcmp(rm[0].note, "Goal"));
        // Data as an object, split across reads
        got = 0;
        feed("{\"Event\":\"StatfeedEvent\",\"Data\":{\"EventName\":\"Demolish\",\"Type\":\"Demolition\",\"MainTarget\":{\"Na");
        T(got == 0);
        feed("me\":\"Me {1}\"},\"SecondaryTarget\":{\"Name\":\"Them\"}}}");
        T(got == 1 && !strcmp(rm[0].note, "Demolition"));
        got = 0;
        feed("{\"Event\":\"StatfeedEvent\",\"Data\":{\"EventName\":\"Demolish\",\"MainTarget\":{\"Name\":\"Them\"},"
             "\"SecondaryTarget\":{\"Name\":\"Me {1}\"}}}");
        T(got == 1 && rm[0].colour == 1 && !strcmp(rm[0].note, "Demolished"));
        got = 0;
        feed("{\"Event\":\"StatfeedEvent\",\"Data\":{\"EventName\":\"EpicSave\",\"Type\":\"Epic Save\",\"MainTarget\":{\"Name\":\"Me {1}\"}}}"
             "{\"Event\":\"StatfeedEvent\",\"Data\":{\"EventName\":\"AerialGoal\",\"Type\":\"Aerial Goal\",\"MainTarget\":{\"Name\":\"Them\"}}}"
             "{\"Event\":\"StatfeedEvent\",\"Data\":{\"EventName\":\"Assist\",\"MainTarget\":{\"Name\":\"Me {1}\"}}}");
        T(got == 2 && !strcmp(rm[0].note, "Epic Save") && !strcmp(rm[1].note, "Assist")); // the other's goal isn't mine
        got = 0;
        const char *goal = "{\"Event\":\"StatfeedEvent\",\"Data\":{\"EventName\":\"Goal\",\"MainTarget\":{\"Name\":\"Me {1}\"}}}";
        rl_feed(&rs, goal, (i32)strlen(goal), [&](const char *msg, i64 len) { got += rl_message(&rs, rle & ~AM_GOAL, msg, len, rm, 8); });
        T(got == 0); // goals unticked
        feed("{\"Event\":\"MatchEnded\",\"Data\":{\"WinnerTeamNum\":1}}");
        T(got == 1 && rm[0].colour == 3 && !strcmp(rm[0].note, "Win") && !rs.me[0]);
        got = 0;
        feed("{\"Event\":\"MatchEnded\",\"Data\":{\"WinnerTeamNum\":1}}");
        T(got == 0); // no player seen since

        // Its ini: the rate set when there is none or it is 0, put back only from Rekodr's rate
        char ini[1024], back[1024];
        rl_ini("", true, ini, sizeof ini);
        T(!strcmp(ini, "[TAGame.MatchStatsExporter_TA]\nPort=49123\nPacketSendRate=30\n"));
        rl_ini(ini, false, back, sizeof back);
        T(!strcmp(back, "[TAGame.MatchStatsExporter_TA]\nPort=49123\nPacketSendRate=0\n"));
        rl_ini("[TAGame.MatchStatsExporter_TA]\r\nPort=49200\r\nPacketSendRate=0\r\n[Other]\r\nX=1\r\n", true, ini, sizeof ini);
        T(!strcmp(ini, "[TAGame.MatchStatsExporter_TA]\r\nPort=49200\r\nPacketSendRate=30\r\n[Other]\r\nX=1\r\n"));
        T(rl_port(ini) == 49200);
        rl_ini("[TAGame.MatchStatsExporter_TA]\nPort=49123\n[Other]\nX=1", true, ini, sizeof ini);
        T(!strcmp(ini, "[TAGame.MatchStatsExporter_TA]\nPort=49123\nPacketSendRate=30\n[Other]\nX=1"));
        rl_ini("[TAGame.MatchStatsExporter_TA]\nPacketSendRate=60\n", true, ini, sizeof ini);
        T(!strcmp(ini, "[TAGame.MatchStatsExporter_TA]\nPacketSendRate=60\n")); // the player's own rate
        rl_ini(ini, false, back, sizeof back);
        T(!strcmp(back, ini));
        T(rl_port("[Other]\nPort=1\n") == 49123);
    }

    // Escape from Tarkov: a raid's start with its map, mode and time left, its end said once, a Scav raid, quests
    // finished and group joins, from lines in the shape of the game's logs
    {
        EftSeen es = {};
        AutoMark em[4];
        u32 ee = AM_GAMES[AMG_TARKOV].events;
        auto line = [&](const char *l, bool old = false) { return eft_line(&es, ee, l, old, em, 4); };
        const char *pre = "2026-10-11 11:03:07.123|1.2.0.0.47965|Info|";
        auto app = [&](const char *msg, bool old = false) {
            char b[512];
            snprintf(b, sizeof b, "%sapplication|%s", pre, msg);
            return line(b, old);
        };
        T(app("Session mode: Pve") == 0 && !strcmp(es.mode, "PvE"));
        T(app("scene preset path:maps/shopping_mall.bundle rcid:shopping_mall.scenespreset.asset") == 0);
        T(!strcmp(es.map, "Interchange"));
        T(app("LocationLoaded:12.5 real:13.1 diff:0.6") == 0);
        T(app("GameStarting:") == 0);
        T(app("GameStarted:60.69(0) real:61.02 diff:0.33") == 1 && !strcmp(em[0].note, "Raid start (Interchange)") && em[0].colour == 5);
        T(!strcmp(em[0].detail, "map=Interchange;mode=PvE;span=raid"));
        T(line("EFT.LocalPlayer:OnGameSessionEnd(ExitStatus, Single, String, String)") == 1 && !strcmp(em[0].note, "Raid end") &&
          !strcmp(em[0].detail, "span_end=raid"));
        T(line("2026-10-11 11:30:00.000|1.2.0.0.47965|Info|backend|---> Request HTTPS, id [1001]: URL: https://x/client/match/local/end. ") == 0); // the same end
        T(line("2026-10-11 11:30:01.000|1.2.0.0.47965|Info|backend|<--- Response HTTPS, id [1001]: URL: https://x/client/match/local/end") == 0);

        // Online: the map from the server's Location, the end from the disconnect
        T(app("scene preset path:maps/customs_preset.bundle rcid:bigmap.scenespreset.asset") == 0 && !strcmp(es.map, "Customs"));
        T(app("TRACE-NetworkGameCreate profileStatus: 'Profileid: abc, Status: Busy, RaidMode: Online, Ip: 1.2.3.4, Port: 17000, Location: TarkovStreets, Sid: x, GameMode: deathmatch, shortId: ABC123'") == 0);
        T(!strcmp(es.map, "Streets of Tarkov"));
        T(app("GameStarted:10.0(0) real:10.2 diff:0.2") == 1 && !strcmp(em[0].note, "Raid start (Streets of Tarkov)"));
        T(line("2026-10-11 12:01:00.000|1.2.0.0.47965|Info|output|Connection.Disconnect() TransportId:0 address:1.2.3.4 Reason:Stop game") == 1);
        T(line("2026-10-11 12:01:00.000|1.2.0.0.47965|Info|output|Connection.Disconnect() TransportId:0 address:1.2.3.4 Reason:Stop game") == 0);
        T(app("TRACE-NetworkGameCreate profileStatus: 'Profileid: abc, Status: Busy, RaidMode: Online, Location: NewPlace, Sid: x'") == 0);
        T(!strcmp(es.map, "NewPlace")); // a map not known by its id
        T(app("scene preset path:maps/unknown_preset.bundle rcid:x") == 0 && !es.map[0]);
        T(app("GameStarted:5.0(0) real:5.0 diff:0") == 1 && !strcmp(em[0].note, "Raid start"));
        T(app("GameStarted:5.0(0) real:5.0 diff:0", true) == 0 && es.in_raid); // an old line marks nothing
        T(line("2026-10-11 12:30:00.000|1.2.0.0.47965|Info|push-notifications|Got notification | UserMatchOver") == 1);

        // Notifications: a chat message about a quest marks nothing, a group join does
        const char *note = "2026-10-11 12:40:00.000|1.2.0.0.47965|Info|push-notifications|Got notification | ";
        char b[256];
        snprintf(b, sizeof b, "%sChatMessageReceived", note);
        T(line(b) == 0);
        T(line("{") == 0 && line("  \"type\": 12,") == 0 && line("    \"text\": \"quest started\",") == 0);
        T(line("    \"templateId\": \"5936d90786f7742b1420ba5b successMessageText\",") == 0); // a reward mail
        snprintf(b, sizeof b, "%sGroupMatchInviteAccept", note);
        T(line(b) == 1 && !strcmp(em[0].note, "Group joined") && em[0].colour == 6);
        T(line(b, true) == 0);
        snprintf(b, sizeof b, "%sGroupMatchUserLeave", note);
        T(line(b) == 0);
        T(eft_line(&es, AM_RAID_START, "2026-10-11 13:00:00.000|1.2.0.0.47965|Info|application|GameStarted:1(0)", false, em, 4) == 1);
        T(eft_line(&es, AM_RAID_START, "2026-10-11 13:20:00.000|1.2.0.0.47965|Info|output|x Reason:Stop game", false, em, 4) == 0); // its tick off
        T(!es.in_raid);

        // A PvE raid as output_000.log has it: other logs' lines copied in, the time left from GameTimer, a quest
        // done from the backend's answer
        es = {};
        const char *o = "2026-11-27 03:36:32.696|1.3.5.0.48914|Info|output|";
        char ob[512];
        auto out = [&](const char *msg) {
            snprintf(ob, sizeof ob, "%s%s", o, msg);
            return line(ob);
        };
        T(out("application|Session mode: Pve") == 0);
        T(out("application|scene preset path:maps/sandbox_start_preset.bundle rcid:Sandbox_SL.ScenesPreset.asset") == 0);
        T(out("GameTimer utcNow:11/26/2026 19:37:30 start:11/26/2026 19:37:30 escape:11/26/2026 20:07:30 PastTime:00:00:00 stop:01/01/0001 00:00:00 (startTime:, sessionTime:)") == 0);
        T(line("EFT.GameTimer:Start(Nullable`1, Nullable`1)") == 0);
        T(out("application|GameStarted:43.51(0) real:58.51(0) diff:15") == 1 && !strcmp(em[0].note, "Raid start (Ground Zero, 30 min)"));
        T(!strcmp(em[0].detail, "map=Ground Zero;mode=PvE;time left=30 min;span=raid"));
        T(es.minutes == 0); // the next raid reads its own
        T(line("2026-11-27 03:43:14.662|1.3.5.0.48914|Info|output|backend|---> Request HTTPS, id [78]: URL: https://gw-pve.escapefromtarkov.com/client/quest/complete. ") == 0);
        T(line("2026-11-27 03:43:16.259|1.3.5.0.48914|Info|output|backend|<--- Response HTTPS, id [78]: URL: https://gw-pve.escapefromtarkov.com/client/quest/complete, DownloadSeconds: 1.572, ParseSeconds: 0.024, SumSeconds: 1.596, ") == 1 &&
          !strcmp(em[0].note, "Quest done") && em[0].colour == 3);
        T(line("2026-11-27 03:43:20.000|1.3.5.0.48914|Info|output|push-notifications|Got notification | ChatMessageReceived") == 0);
        T(line("    \"templateId\": \"5936d90786f7742b1420ba5b successMessageText\",") == 0);
        T(line("2026-11-27 03:50:00.000|1.3.5.0.48914|Info|output|backend|<--- Response HTTPS, id [90]: URL: https://x/client/quest/complete, ") == 1);
        T(line("2026-11-27 03:55:00.000|1.3.5.0.48914|Info|output|backend|<--- Response HTTPS, id [91]: URL: https://x/client/match/local/end, ") == 1);
        T(line("2026-11-27 03:55:05.000|1.3.5.0.48914|Info|output|backend|<--- Response HTTPS, id [92]: URL: https://x/client/game/profile/list, ") == 0);
        T(out("application|scene preset path:maps/factory_day_preset.bundle rcid:x") == 0); // the next raid loading
        T(out("backend|---> Request HTTPS, id [93]: URL: https://x/client/game/profile/savage/regenerate. ") == 0); // not after a raid
        T(eft_raid_minutes("GameTimer utcNow:11/26/2026 23:50:00 start:11/26/2026 23:40:00 escape:11/27/2026 00:35:00") == 45);
        T(eft_raid_minutes("GameTimer utcNow:11/26/2026 19:37:30 escape:11/26/2026 19:37:30") == 0 && eft_raid_minutes("GameTimer x") == 0);

        // A PvP Scav raid joined late (Calvin's Factory raid, redacted): the time left, not the whole raid; the end
        // from the WebSocket message, then once from the disconnect; its side not known at the start, so Scav is
        // said once after it, as an amend of the raid
        es = {};
        const char *v = "2026-11-27 04:01:14.000|1.3.5.0.48914|Info|output|";
        auto pvp = [&](const char *msg) {
            snprintf(ob, sizeof ob, "%s%s", v, msg);
            return line(ob);
        };
        T(pvp("application|Session mode: Regular") == 0 && !strcmp(es.mode, "PvP"));
        T(pvp("application|scene preset path:maps/factory_day_preset.bundle rcid:factory_day.scenespreset.asset") == 0);
        T(pvp("application|TRACE-NetworkGameCreate profileStatus: 'Profileid: <id>, Status: Busy, RaidMode: Online, Ip: <ip>, Port: <port>, Location: factory4_day, Sid: <sid>, GameMode: deathmatch, shortId: <id>'") == 0);
        T(pvp("GameTimer utcNow:11/26/2026 20:05:07 start:11/26/2026 19:58:38 escape:11/26/2026 20:18:38 PastTime:00:06:28.38 stop:01/01/0001 00:00:00 (startTime:, sessionTime:00:20:00)") == 0);
        T(pvp("application|GameStarted:92.06(92.06) real:92.10(92.10) diff:0.04") == 1 && !strcmp(em[0].note, "Raid start (Factory, 14 min)"));
        T(!strcmp(em[0].detail, "map=Factory;mode=PvP;time left=14 min;span=raid"));
        T(pvp("backend|WebSocketSharp - binary message received: type=Notification, id=<id>, payloadType=userMatchOver, payloadLength=396") == 1 && !strcmp(em[0].note, "Raid end"));
        T(pvp("output|Connection.Disconnect() TransportId:0 address:<ip> Reason:Stop game") == 0);
        T(pvp("output|DevLog FinishScavSession") == 1 && em[0].amend && !em[0].note[0] && !strcmp(em[0].detail, "side=Scav") && em[0].colour == EFT_SCAV);
        T(pvp("backend|---> Request HTTPS, id [120]: URL: https://gw-pvp.escapefromtarkov.com/client/game/profile/savage/regenerate. ") == 0);
        T(pvp("backend|---> Request HTTPS, id [130]: URL: https://gw-pvp.escapefromtarkov.com/client/game/profile/savage/regenerate. ") == 0);

        // The side from the start: the raid's profile isn't the PMC's, so a Scav's, in its colour, and nothing said
        // after it; then the PMC's own raid
        es = {};
        T(pvp("application|CompleteSelectedProfile ProfileId:5fe7c0 AccountId:1") == 0 && !strcmp(es.pmc, "5fe7c0"));
        T(pvp("application|scene preset path:maps/factory_day_preset.bundle rcid:factory_day.scenespreset.asset") == 0);
        T(pvp("application|TRACE-NetworkGameCreate profileStatus: 'Profileid: 5fe7bf, Status: Busy, Location: factory4_day, Sid: x'") == 0);
        T(pvp("application|GameStarted:1(1)") == 1 && !strcmp(em[0].detail, "map=Factory;side=Scav;span=raid") && em[0].colour == EFT_SCAV);
        T(pvp("output|x Reason:Stop game") == 1 && !strcmp(em[0].note, "Raid end") && em[0].colour == EFT_SCAV);
        T(pvp("output|DevLog FinishScavSession") == 0);
        T(pvp("application|scene preset path:maps/factory_day_preset.bundle rcid:factory_day.scenespreset.asset") == 0);
        T(pvp("application|TRACE-NetworkGameCreate profileStatus: 'Profileid: 5fe7c0, Status: Busy, Location: factory4_day, Sid: x'") == 0);
        T(pvp("application|GameStarted:1(1)") == 1 && !strcmp(em[0].detail, "map=Factory;side=PMC;span=raid") && em[0].colour == EFT_PMC);
        T(pvp("output|x Reason:Stop game") == 1 && em[0].colour == EFT_PMC);

        // Only the output log is read, with or without the run's name before it
        T(eft_log_kind("output_000.log") == 0);
        T(eft_log_kind("2026.10.11_11-03-07_1.2.0.0.47965 output_001.log") == 0);
        T(eft_log_kind("application_000.log") == -1 && eft_log_kind("backend.log") == -1);
        T(eft_log_kind("errors_000.log") == -1 && eft_log_kind("output_000.txt") == -1);
        T(eft_log_kind("myoutput_000.log") == -1);
    }

    // Hearthstone: the player is whoever this PC sent the mulligan for; their win is said once a game
    {
        HsSeen hs = {};
        AutoMark hm[4];
        u32 hse = AM_GAMES[AMG_HEARTHSTONE].events;
        const char *pre = "D 20:01:02.0000000 ";
        auto line = [&](const char *l, bool old = false) {
            char b[512];
            snprintf(b, sizeof b, "%s%s", pre, l);
            return hs_line(&hs, hse, b, old, hm, 4);
        };
        T(line("GameState.DebugPrintPower() - CREATE_GAME") == 0);
        line("GameState.DebugPrintEntityChoices() - id=1 Player=Them#2222 TaskList= ChoiceType=MULLIGAN CountMin=0 CountMax=3");
        line("GameState.DebugPrintEntityChoices() - id=2 Player=Me#1234 TaskList= ChoiceType=MULLIGAN CountMin=0 CountMax=4");
        T(!hs.me[0]);
        line("GameState.SendChoices() - id=2 ChoiceType=MULLIGAN");
        T(!strcmp(hs.me, "Me#1234"));
        T(line("GameState.DebugPrintPower() - TAG_CHANGE Entity=Them#2222 tag=PLAYSTATE value=WON") == 0);
        T(line("GameState.DebugPrintPower() - TAG_CHANGE Entity=Me#1234 tag=PLAYSTATE value=WON") == 1 && hm[0].colour == 3);
        T(line("PowerTaskList.DebugPrintPower() -     TAG_CHANGE Entity=Me#1234 tag=PLAYSTATE value=WON") == 0); // the same win
        line("PowerTaskList.DebugPrintPower() - CREATE_GAME");
        T(line("GameState.DebugPrintPower() - TAG_CHANGE Entity=Me#1234 tag=PLAYSTATE value=WON", true) == 0); // an old line
        line("GameState.DebugPrintPower() - CREATE_GAME");
        T(line("GameState.DebugPrintPower() - TAG_CHANGE Entity=Me#1234 tag=PLAYSTATE value=WONDER") == 0);
        T(line("GameState.DebugPrintPower() - TAG_CHANGE Entity=Me#1234 tag=PLAYSTATE value=LOST") == 0);

        // log.config: Rekodr's [Power] in and out, a [Power] of the player's own left as it is
        char hcfg[1024], back[1024];
        hs_log_config("", true, hcfg, sizeof hcfg);
        T(!strncmp(hcfg, "[Power]\nLogLevel=1\nFilePrinting=true\n", 37));
        T(hs_log_config(hcfg, false, back, sizeof back) == 0);
        hs_log_config("[Zone]\r\nLogLevel=1", true, hcfg, sizeof hcfg);
        T(!strncmp(hcfg, "[Zone]\r\nLogLevel=1\n[Power]\n", 27));
        hs_log_config(hcfg, false, back, sizeof back);
        T(!strcmp(back, "[Zone]\r\nLogLevel=1\n"));
        const char *own = "[Power]\nLogLevel=1\nFilePrinting=true\n[Zone]\nLogLevel=1\n";
        hs_log_config(own, true, hcfg, sizeof hcfg);
        T(!strcmp(hcfg, own));
    }

    // War Thunder: the battle log's lines of the typed name, read once each, and the mission's end
    {
        WtSeen ws = {};
        ws.last = -1;
        str_set(ws.me, "Me");
        AutoMark wm[8];
        u32 wte = AM_GAMES[AMG_WAR_THUNDER].events;
        const char *first = "{\"events\":[],\"damage\":[{\"id\":1,\"msg\":\"Me (Tiger E) destroyed Them (T-34)\",\"sender\":\"\",\"enemy\":false,\"mode\":\"\"}]}";
        T(wt_hudmsg(&ws, wte, first, (i64)strlen(first), wm, 8) == 0 && ws.last == 1); // there before: old
        const char *wmore = "{\"events\":[],\"damage\":["
                           "{\"id\":1,\"msg\":\"Me (Tiger E) destroyed Them (T-34)\"},"
                           "{\"id\": 2,\"msg\":\"=SQD= Me (Spitfire) shot down Them (Bf 109)\"},"
                           "{\"id\":3,\"msg\":\"Me (Spitfire) set afire Them (Bf 109)\"},"
                           "{\"id\":4,\"msg\":\"Them (Bf 109) shot down Me (Spitfire)\"},"
                           "{\"id\":5,\"msg\":\"NotMe (Spitfire) shot down Them (Bf 109)\"},"
                           "{\"id\":6,\"msg\":\"Me (Spitfire) has crashed.\"}]}";
        T(wt_hudmsg(&ws, wte, wmore, (i64)strlen(wmore), wm, 8) == 3 && ws.last == 6);
        T(wm[0].colour == 4 && !strcmp(wm[0].note, "Kill") && wm[1].colour == 1 && wm[2].colour == 1);
        T(wt_hudmsg(&ws, wte, "{\"damage\":[]}", 13, wm, 8) == 0 && ws.last == 6); // nothing newer
        const char *next = "{\"damage\":[{\"id\":1,\"msg\":\"Me (Tiger E) destroyed Them (T-34)\"}]}";
        T(wt_hudmsg(&ws, wte, next, (i64)strlen(next), wm, 8) == 1 && ws.last == 1); // a new battle
        T(wt_hudmsg(&ws, wte & ~AM_KILL, wmore, (i64)strlen(wmore), wm, 8) == 2); // kills unticked

        const char *run = "{\"objectives\":[],\"status\":\"running\"}", *won = "{\"objectives\":[],\"status\":\"success\"}",
                   *lost = "{\"status\":\"fail\"}";
        T(wt_mission(&ws, wte, won, (i64)strlen(won), wm, 8) == 0); // not seen running
        T(wt_mission(&ws, wte, run, (i64)strlen(run), wm, 8) == 0);
        T(wt_mission(&ws, wte, won, (i64)strlen(won), wm, 8) == 1 && wm[0].colour == 3 && !strcmp(wm[0].note, "Mission won"));
        T(wt_mission(&ws, wte, won, (i64)strlen(won), wm, 8) == 0);
        wt_mission(&ws, wte, run, (i64)strlen(run), wm, 8);
        T(wt_mission(&ws, wte, lost, (i64)strlen(lost), wm, 8) == 1 && wm[0].colour == 1);
    }

    // autoexec.cfg: Rekodr's line in and out, the player's lines as they were
    char ax[512];
    T(tf2_autoexec("", true, ax, sizeof ax) > 0 && !strcmp(ax, "con_logfile console.log // " APP_NAME " reads it for markers\n"));
    T(tf2_autoexec(ax, false, ax + 256, 256) == 0);
    const char *own = "bind f \"say hi\"\r\nfov_desired 90";
    tf2_autoexec(own, true, ax, sizeof ax);
    T(!strncmp(ax, "bind f \"say hi\"\r\nfov_desired 90\ncon_logfile", 43));
    char back[512];
    tf2_autoexec(ax, true, back, sizeof back);
    T(!strcmp(ax, back)); // on twice: one line
    tf2_autoexec(ax, false, back, sizeof back);
    T(!strcmp(back, "bind f \"say hi\"\r\nfov_desired 90\n"));
}

// The games' own settings files while another program has them, so that they can't be read, or can be read but not
// written: they stay as they are, and what is to be turned off is still known at the next try, which changes only
// Rekodr's lines
TEST(test_automarks_files_unread)
{
    wchar_t temp[MAX_PATH], old_home[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    Path keep_local = g_app.paths.local_dir, dir = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-tests-amunread-%lu", temp, GetCurrentProcessId());
    remove_tree(dir);
    SHCreateDirectoryExW(0, path_join(dir, L"gsicfg").s, 0);
    bool had_home = GetEnvironmentVariableW(L"REKODR_HOME", old_home, MAX_PATH) > 0;
    SetEnvironmentVariableW(L"REKODR_HOME", dir.s); // a test copy's files are in its own home
    g_app.paths.local_dir = dir;
    static void (*const set[])(bool) = {[](bool on) { am_tf2_cfg(L"", on); }, [](bool on) { am_rl_cfg(L"", on); },
                                        am_hs_cfg};
    static const struct { const wchar_t *file; const char *own, *line; const wchar_t *flag; } games[] = {
        {L"gsicfg\\tf2_autoexec.cfg", "bind f \"say hi\"\n", "con_logfile console.log", 0},
        {L"gsicfg\\rl_DefaultStatsAPI.ini", "[Other]\nX=1\n", "PacketSendRate=30", RL_FLAG},
        {L"gsicfg\\hs_log.config", "[Zone]\nLogLevel=1\n", "[Power]", L"hs_logconfig_on"},
    };
    g_read_fail = read_fail_one;
    t_fail_entry = 0;
    for (i32 i = 0; i < COUNT(games); i++) {
        const auto &g = games[i];
        t_fail_path = path_join(dir, g.file);
        put_file(t_fail_path, g.own);
        auto has = [&](const char *what) {
            char *text = read_file(t_fail_path.s, 0);
            bool is = text && strstr(text, what);
            free(text);
            return is;
        };
        for (i32 on = 1; on >= 0; on--) {
            t_fail_times = 1;
            set[i](on != 0);
            T(!t_fail_times && has(g.own) && has(g.line) == !on);
            HANDLE held = CreateFileW(t_fail_path.s, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
            T(held != INVALID_HANDLE_VALUE);
            set[i](on != 0);
            T(has(g.own) && has(g.line) == !on && (!g.flag || path_exists(path_join(dir, g.flag).s) == !on));
            CloseHandle(held);
            set[i](on != 0);
            T(has(g.own) && has(g.line) == (on != 0) && (!g.flag || path_exists(path_join(dir, g.flag).s) == (on != 0)));
        }
    }
    g_read_fail = 0;
    g_am_unread = false, g_am_tries = {};
    // Held past the last try, it isn't looked at again by itself; a switch that changes still does, and one that can be
    // read starts the tries over
    const u32 keep_tries = READ_TRIES_MS;
    g_read_fail = read_fail_one;
    t_fail_path = path_join(dir, games[0].file);
    put_file(t_fail_path, games[0].own);
    T(am_apply_wait() == INFINITE);
    t_fail_times = 1;
    set[0](true);
    T(!t_fail_times && g_am_unread && !g_am_tries.over && am_apply_wait() == AM_UNREAD_MS);
    READ_TRIES_MS = 0;
    t_fail_times = 1;
    set[0](true);
    T(!t_fail_times && g_am_unread && g_am_tries.over && am_apply_wait() == INFINITE);
    g_am_unread = false;
    set[0](true);
    char *now = read_file(t_fail_path.s, 0);
    T(now && strstr(now, games[0].own) && strstr(now, games[0].line) && !g_am_unread);
    free(now);
    READ_TRIES_MS = keep_tries;
    g_read_fail = 0;
    g_am_unread = false, g_am_tries = {};
    // One with a 0 byte in it stays byte for byte as it is, on and off, and isn't tried again every half minute
    static const char odd[] = "bind x\0y\r\n";
    const i64 odd_n = sizeof odd - 1;
    for (i32 i = 0; i < COUNT(games); i++) {
        Path file = path_join(dir, games[i].file);
        FILE *f = _wfopen(file.s, L"wb");
        T(f && fwrite(odd, 1, odd_n, f) == (size_t)odd_n);
        if (f) fclose(f);
        if (games[i].flag) put_file(path_join(dir, games[i].flag), ""); // Rekodr turned it on once
        for (i32 on = 1; on >= 0; on--) {
            set[i](on != 0);
            i64 n = 0;
            char *text = read_file(file.s, &n);
            T(text && n == odd_n && !memcmp(text, odd, odd_n) && !g_am_unread);
            free(text);
        }
    }
    SetEnvironmentVariableW(L"REKODR_HOME", had_home ? old_home : 0);
    g_app.paths.local_dir = keep_local;
    remove_tree(dir);
}

// Writes `n` lines "<16 hex key>\t<time>", keys 1 to n, at time `t`, after `first` (a line before them, or "").
static void seen_file(const Path &file, i32 n, i64 t, const char *first)
{
    FILE *f = _wfopen(file.s, L"wb");
    fputs(first, f);
    for (i32 i = 1; i <= n; i++) fprintf(f, "%016llx\t%lld\n", (unsigned long long)i, (long long)t);
    fclose(f);
}

// The lists of what was marked already, so nothing is marked twice: rust.tsv (Rust's log) and replays.tsv (finished
// replays). Lines "<16 hex key>\t<time>", a line that doesn't read skipped, at most the list's size read; the oldest
// goes when full. Rust's match a key within RUST_SAME_US; the replays' the key alone, and adding one drops those
// older than REPLAYS_KEEP and writes the list.
TEST(test_seen_stores)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path keep_local = g_app.paths.local_dir;
    swprintf(g_app.paths.local_dir.s, MAX_PATH, L"%lsrekodr-seen-%u", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.local_dir.s, 0);
    static SeenEntry keep_rust[RUST_SEEN_MAX];
    static SeenEntry keep_rp[REPLAYS_SEEN_MAX];
    memcpy(keep_rust, g_rust.seen, sizeof keep_rust);
    memcpy(keep_rp, g_rp.seen, sizeof keep_rp);
    i32 keep_rust_n = g_rust.seen_count, keep_rp_n = g_rp.seen_count;
    bool keep_rust_loaded = g_rust.loaded, keep_rp_loaded = g_rp.loaded;

    // Rust
    g_rust.seen_count = 0;
    RustMark m = {};
    m.key = 0xabc, m.t_us = 1000000;
    rust_seen_add(m);
    m.key = 0xdef, m.t_us = 5000000;
    rust_seen_add(m);
    rust_seen_write();
    char *text = read_file(rust_seen_path().s, 0);
    T(text && !strcmp(text, "0000000000000abc\t1000000\n0000000000000def\t5000000\n"));
    free(text);
    g_rust.seen_count = 0;
    g_rust.loaded = false;
    rust_seen_load();
    T(g_rust.loaded && g_rust.seen_count == 2);
    m.key = 0xabc, m.t_us = 1000000 + RUST_SAME_US;
    T(rust_seen(m));
    m.t_us = 1000000 - RUST_SAME_US - 1;
    T(!rust_seen(m));
    m.key = 0xdef, m.t_us = 5000000;
    T(rust_seen(m));
    m.key = 0x123;
    T(!rust_seen(m));
    seen_file(rust_seen_path(), RUST_SEEN_MAX + 1, 7, "not a line\n");
    rust_seen_load();
    m.t_us = 7;
    m.key = 1;
    bool first = rust_seen(m);
    m.key = RUST_SEEN_MAX + 1;
    T(g_rust.seen_count == RUST_SEEN_MAX && first && !rust_seen(m)); // the bad line skipped, the last past the size
    rust_seen_add(m); // full: key 1 goes
    bool now_last = rust_seen(m);
    m.key = 1;
    T(g_rust.seen_count == RUST_SEEN_MAX && now_last && !rust_seen(m));
    DeleteFileW(rust_seen_path().s);
    g_rust.seen_count = 0;
    g_rust.loaded = false;
    rust_seen_load();
    T(g_rust.loaded && g_rust.seen_count == 0);

    // Replays
    i64 now = now_us();
    g_rp.seen_count = 0;
    replays_seen_add(0x11, now - REPLAYS_KEEP - 1000000);
    replays_seen_add(0x22, now); // drops 0x11, older than REPLAYS_KEEP
    T(g_rp.seen_count == 1 && replays_seen(0x22) && !replays_seen(0x11));
    char want[64];
    snprintf(want, sizeof want, "0000000000000022\t%lld\n", (long long)now);
    text = read_file(replays_seen_path().s, 0);
    T(text && !strcmp(text, want));
    free(text);
    g_rp.seen_count = 0;
    g_rp.loaded = false;
    replays_seen_load();
    T(g_rp.loaded && g_rp.seen_count == 1 && replays_seen(0x22));
    seen_file(replays_seen_path(), REPLAYS_SEEN_MAX + 1, now, "x\t1\n");
    replays_seen_load();
    T(g_rp.seen_count == REPLAYS_SEEN_MAX && replays_seen(1) && !replays_seen(REPLAYS_SEEN_MAX + 1));
    replays_seen_add(REPLAYS_SEEN_MAX + 1, now); // full: key 1 goes
    T(g_rp.seen_count == REPLAYS_SEEN_MAX && !replays_seen(1) && replays_seen(REPLAYS_SEEN_MAX + 1));
    g_rp.seen_count = 0;
    replays_seen_load();
    T(g_rp.seen_count == REPLAYS_SEEN_MAX && !replays_seen(1) && replays_seen(2));

    memcpy(g_rust.seen, keep_rust, sizeof keep_rust);
    memcpy(g_rp.seen, keep_rp, sizeof keep_rp);
    g_rust.seen_count = keep_rust_n, g_rp.seen_count = keep_rp_n;
    g_rust.loaded = keep_rust_loaded, g_rp.loaded = keep_rp_loaded;
    remove_tree(g_app.paths.local_dir);
    g_app.paths.local_dir = keep_local;
}

// Programs of another account signed in at once, each in a Windows session of its own, don't count
TEST(test_other_account_programs)
{
    DWORD mine = 0;
    T(ProcessIdToSessionId(GetCurrentProcessId(), &mine));
    i32 right = 0, wrong = 0, others = 0;
    wchar_t other[MAX_PATH] = L"";
    process_each_on_pc([&](const ProcEntry &e) {
        if (!e.here) others++;
        // services.exe runs in Windows' own session only
        if (!e.here && !_wcsicmp(e.exe, L"services.exe")) wcscpy_s(other, e.exe);
        DWORD session = 0;
        if (!e.pid || !ProcessIdToSessionId(e.pid, &session)) return true; // the idle process, or one gone since
        (e.here == (session == mine) ? right : wrong)++;
        return true;
    });
    T(right > 10 && !wrong && others > 0);
    if (mine) T(other[0] && !process_find(other)); // it runs, in another session
    bool self = false, stray = false;
    process_each([&](const ProcEntry &e) {
        if (e.pid == GetCurrentProcessId()) self = true;
        if (!e.here) stray = true;
        return true;
    });
    T(self && !stray && process_parent(GetCurrentProcessId()));

    T(am_shared_bits(L"rustclient.exe") == 1u << AMG_RUST && !am_shared_bits(L"notepad.exe") && !am_shared_bits(L""));
    T(am_shared_bits(L"PathOfExileSteam.exe") == (1u << AMG_POE | 1u << AMG_POE2));
    i64 keep = g_am.elsewhere_us[AMG_RUST], now = now_us();
    g_am.elsewhere_us[AMG_RUST] = 0;
    T(!am_elsewhere(AMG_RUST)); // never seen in another account
    g_am.elsewhere_us[AMG_RUST] = now;
    T(am_elsewhere(AMG_RUST) && !am_elsewhere(AMG_CS2));
    g_am.elsewhere_us[AMG_RUST] = now - 60000000; // closed there a minute ago: its log is read, its replays not yet
    T(!am_elsewhere(AMG_RUST) && am_elsewhere(AMG_RUST, 120000000));
    g_am.elsewhere_us[AMG_RUST] = keep;

    // What was done here before the other account started the game, or after it closed there, is this player's
    const i64 s = 1000000, keep_us = g_am.elsewhere_us[AMG_TARKOV], keep_from = g_am.elsewhere_from[AMG_TARKOV];
    g_am.elsewhere_us[AMG_TARKOV] = g_am.elsewhere_from[AMG_TARKOV] = 0;
    T(!am_theirs(AMG_TARKOV, now)); // never seen there
    am_elsewhere_seen(AMG_TARKOV, now, now - 30 * s);
    T(!am_theirs(AMG_TARKOV, now - 31 * s) && am_theirs(AMG_TARKOV, now - 29 * s) && am_theirs(AMG_TARKOV, now));
    am_elsewhere_seen(AMG_TARKOV, now + 200 * s, now + 170 * s); // still, or again soon: one stretch
    T(!am_theirs(AMG_TARKOV, now - 31 * s) && am_theirs(AMG_TARKOV, now + 100 * s));
    T(am_theirs(AMG_TARKOV, now + 230 * s) && !am_theirs(AMG_TARKOV, now + 260 * s)); // its last lines; then closed
    am_elsewhere_seen(AMG_TARKOV, now + 900 * s, now + 870 * s); // started there again much later
    T(!am_theirs(AMG_TARKOV, now + 600 * s) && am_theirs(AMG_TARKOV, now + 880 * s));
    g_am.elsewhere_us[AMG_TARKOV] = 0;
    am_elsewhere_seen(AMG_TARKOV, now, 0); // there at the first look: it may have run all along
    T(am_theirs(AMG_TARKOV, now - 3600 * s));
    g_am.elsewhere_us[AMG_TARKOV] = keep_us, g_am.elsewhere_from[AMG_TARKOV] = keep_from;
}
