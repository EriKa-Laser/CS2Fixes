/**
 * =============================================================================
 * CS2Fixes
 * Copyright (C) 2023-2026 Source2ZE
 * =============================================================================
 *
 * This program is free software; you can redistribute it and/or modify it under
 * the terms of the GNU General Public License, version 3.0, as published by the
 * Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE.  See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "map_votes.h"
#include "commands.h"
#include "common.h"
#include "ctimer.h"
#include "engine2/inetworkgameserver.h"
#include "engine2/ivengineserver2.h"
#include "entity/cgamerules.h"
#include "entity/customhudlayout.h"
#include "eventlistener.h"
#include "mapmigrations.h"
#include "playermanager.h"
#include "steam/steam_gameserver.h"
#include "tier0/tier0_strtools.h"
#include "tier0/utlvector.h"
#undef snprintf
#include "vendor/nlohmann/json.hpp"
#include "votemanager.h"
#include <fstream>
#include <playerslot.h>
#include <random>
#include <stdio.h>

// Per-map overrides from maplist.jsonc, applied on top of the workshop collection entries.
static ordered_json g_jsonMapOverrides;

CMapVoteSystem* g_pMapVoteSystem = nullptr;

CConVar<float> g_cvarVoteMapsCooldown("cs2f_vote_maps_cooldown", FCVAR_NONE, "Default number of hours until a map can be played again i.e. cooldown", 6.0f);
CConVar<float> g_cvarVoteMapsCooldownRng("cs2f_vote_maps_cooldown_rng", FCVAR_NONE, "Randomness range in both directions to apply to map cooldowns", 0.0f);
CConVar<int> g_cvarVoteMaxNominations("cs2f_vote_max_nominations", FCVAR_NONE, "Number of nominations to include per vote, out of a maximum of 10", 10, true, 0, true, 10);
CConVar<int> g_cvarVoteMaxMaps("cs2f_vote_max_maps", FCVAR_NONE, "Number of total maps to include per vote, including nominations, out of a maximum of 10", 10, true, 2, true, 10);
CConVar<int> g_cvarVoteBypassCooldownMaxCount("cs2f_vote_bypass_cd_max_count", FCVAR_NONE, "Maximum amount of players allowed to enable bypassing map cooldowns", 0, true, 0, false, 0);
CConVar<bool> g_cvarVoteHudEnable("cs2f_vote_hud", FCVAR_NONE, "Use the custom HUD map vote (5 maps + extend) instead of the engine end-of-match vote", true);
CConVar<float> g_cvarVoteHudDuration("cs2f_vote_hud_duration", FCVAR_NONE, "Seconds the HUD map vote stays open", 30.0f, true, 5.0f, false, 120.0f);


#define HUD_VOTE_MAX_MAPS 5
#define HUD_VOTE_MAX_OPTIONS 6

static const char* const kHudTextUnset = "\xE6\x97\xA0";
static const char* const kHudTextDash = "\xE2\x80\x94";
static const char* const kHudTextExtend = "\xE4\xBF\x9D\xE6\x8C\x81\xE5\xBD\x93\xE5\x89\x8D\xE5\x9C\xB0\xE5\x9B\xBE";
static const char* const kHudTextVotesSuffix = " \xE7\xA5\xA8";

CON_COMMAND_CHAT_FLAGS(reload_map_list, "- Reload map list, also reloads current map on completion", ADMFLAG_ROOT)
{
	if (!g_cvarVoteManagerEnable.Get())
		return;

	if (g_pMapVoteSystem->ReloadMapList())
		ClientPrint(player, HUD_PRINTTALK, CHAT_PREFIX "Map list reloaded!");
	else
		ClientPrint(player, HUD_PRINTTALK, CHAT_PREFIX "Failed to reload map list!");
}

CON_COMMAND_CHAT_FLAGS(map, "<name/id> - Change map", ADMFLAG_CHANGEMAP)
{
	if (!g_cvarVoteManagerEnable.Get())
		return;

	if (args.ArgC() < 2)
	{
		ClientPrint(player, HUD_PRINTTALK, CHAT_PREFIX "Usage: !map <name/id>");
		return;
	}

	g_pMapVoteSystem->HandlePlayerMapLookup(player, args[1], true, [](std::shared_ptr<CMap> pMap, CCSPlayerController* pController) {
		CTimer::Create(5.0f, TIMERFLAG_MAP, [pMap]() {
			pMap->Load();
			return -1.0f;
		});

		// Map migrations need map info ahead of time
		if (pMap->GetWorkshopId() != 0)
			CMapSystemWorkshopDetailsQuery::Create(pMap->GetWorkshopId());

		ClientPrintAll(HUD_PRINTTALK, CHAT_PREFIX "Changing map to \x06%s\x01...", pMap->GetName());
	});
}

CON_COMMAND_CHAT_FLAGS(setnextmap, "[name/id] - Force next map (empty to clear forced next map)", ADMFLAG_CHANGEMAP)
{
	if (!g_cvarVoteManagerEnable.Get())
		return;

	g_pMapVoteSystem->ForceNextMap(player, args.ArgC() < 2 ? "" : args[1]);
}

CON_COMMAND_CHAT(nominate, "[mapname] - Nominate a map (empty to clear nomination or list all maps)")
{
	if (!g_cvarVoteManagerEnable.Get() || !player)
		return;

	g_pMapVoteSystem->AttemptNomination(player, args.ArgC() < 2 ? "" : args[1]);
}

// Short pinyin alias for !nominate (yd = 预定).
static auto nominate_yd_chat_command = CChatCommand::Create("yd", nominate_callback, "[mapname] - Nominate a map (empty to clear nomination or list all maps)");

CON_COMMAND_CHAT(nomlist, "- List the list of nominations")
{
	if (!g_cvarVoteManagerEnable.Get())
		return;

	if (g_pMapVoteSystem->GetForcedNextMap())
	{
		ClientPrint(player, HUD_PRINTTALK, CHAT_PREFIX "Nominations are disabled because the next map has been forced to \x06%s\x01.", g_pMapVoteSystem->GetForcedNextMap()->GetName());
		return;
	}

	std::unordered_map<int, int> mapNominatedMaps = g_pMapVoteSystem->GetNominatedMaps();

	if (mapNominatedMaps.size() == 0)
	{
		ClientPrint(player, HUD_PRINTTALK, CHAT_PREFIX "No maps have been nominated yet!");
		return;
	}

	ClientPrint(player, HUD_PRINTTALK, CHAT_PREFIX "Current nominations:");

	for (auto pair : mapNominatedMaps)
		ClientPrint(player, HUD_PRINTTALK, CHAT_PREFIX "- %s (%d time%s)\n", g_pMapVoteSystem->GetMapName(pair.first), pair.second, pair.second > 1 ? "s" : "");
}

CON_COMMAND_CHAT(mapcooldowns, "- List the maps currently in cooldown")
{
	if (!g_cvarVoteManagerEnable.Get())
		return;

	// Use a new vector, because we want to sort the command output
	std::vector<std::pair<std::string, float>> vecCooldowns;

	for (std::shared_ptr<CCooldown> pCooldown : g_pMapVoteSystem->GetMapCooldowns())
	{
		// Only print maps that are added to maplist.cfg
		if (pCooldown->IsOnCooldown() && g_pMapVoteSystem->GetMapFromString(pCooldown->GetMapName()))
			vecCooldowns.push_back(std::make_pair(pCooldown->GetMapName(), pCooldown->GetCurrentCooldown()));
	}

	if (vecCooldowns.size() == 0)
	{
		ClientPrint(player, HUD_PRINTTALK, CHAT_PREFIX "There are no maps on cooldown!");
		return;
	}

	ClientPrint(player, HUD_PRINTTALK, CHAT_PREFIX "The list of maps in cooldown will be shown in console.");
	ClientPrint(player, HUD_PRINTCONSOLE, "The list of maps in cooldown is:");

	std::sort(vecCooldowns.begin(), vecCooldowns.end(), [](auto left, auto right) {
		return left.second < right.second;
	});

	for (auto pair : vecCooldowns)
		ClientPrint(player, HUD_PRINTCONSOLE, "- %s (%s)", pair.first.c_str(), g_pMapVoteSystem->GetMapCooldownText(pair.first.c_str(), true).c_str());
}

CON_COMMAND_CHAT(nextmap, "- Check the next map if it was forced")
{
	if (!g_cvarVoteManagerEnable.Get())
		return;

	if (!g_pMapVoteSystem->GetForcedNextMap())
	{
		ClientPrint(player, HUD_PRINTTALK, CHAT_PREFIX "Next map is pending vote, no map has been forced.");
		return;
	}

	ClientPrint(player, HUD_PRINTTALK, CHAT_PREFIX "Next map is \x06%s\x01.", g_pMapVoteSystem->GetForcedNextMap()->GetName());
}

CON_COMMAND_CHAT(maplist, "- List the maps in the server")
{
	g_pMapVoteSystem->PrintMapList(player);
}

bool CMap::IsAvailable()
{
	auto pThis = shared_from_this();

	if (GetCooldown()->IsOnCooldown())
		return false;

	if (*g_pMapVoteSystem->GetCurrentMap() == *pThis)
		return false;

	if (!IsEnabled())
		return false;

	int iOnlinePlayers = g_playerManager->GetOnlinePlayerCount(false);
	bool bMeetsMaxPlayers = iOnlinePlayers <= GetMaxPlayers();
	bool bMeetsMinPlayers = iOnlinePlayers >= GetMinPlayers();
	return bMeetsMaxPlayers && bMeetsMinPlayers;
}

bool CMap::Load()
{
	if (IsMissingIdentifier())
		return false;

	if (GetWorkshopId() == 0)
	{
		g_pEngineServer2->ChangeLevel(GetName(), nullptr);
	}
	else
	{
		// A client-hosted (listen) server only mounts workshop items it is subscribed to,
		// so subscribe and download before asking the engine to switch to the map.
		if (GetSteamUGC())
		{
			GetSteamUGC()->SubscribeItem(GetWorkshopId());
			GetSteamUGC()->DownloadItem(GetWorkshopId(), false);
		}

		std::string strCommand = "host_workshop_map " + std::to_string(GetWorkshopId());
		CTimer::Create(1.0f, TIMERFLAG_NONE, [strCommand]() {
			g_pEngineServer2->ServerCommand(strCommand.c_str());
			return -1.0f;
		});
	}

	return true;
}

std::shared_ptr<CCooldown> CMap::GetCooldown()
{
	return g_pMapVoteSystem->GetMapCooldown(GetName());
}

std::string CMap::GetCooldownText(bool bPlural)
{
	return g_pMapVoteSystem->GetMapCooldownText(GetName(), bPlural);
}

void CMapVoteSystem::OnLevelInit(const char* pszMapName)
{
	if (!g_cvarVoteManagerEnable.Get())
		return;

	m_bIsVoteOngoing = false;
	m_bIntermissionStarted = false;
	m_pForcedNextMap = nullptr;
	m_bMapChangeScheduled = false;
	m_bHudVoteStartedByIntermission = false;
	m_bHudVote = false;
	m_bHudExtendOption = false;
	m_iHudVoteTimeLeft = 0;
	m_pHudVoteTimer.reset();
	DestroyHudVote();

	for (int i = 0; i < MAX_PLAYERS; i++)
		ClearPlayerInfo(i);

	// Delay one tick to override any .cfg's
	CTimer::Create(0.02f, TIMERFLAG_MAP, []() {
		g_pEngineServer2->ServerCommand("mp_match_end_changelevel 0");
		g_pEngineServer2->ServerCommand(g_cvarVoteHudEnable.Get() ? "mp_endmatch_votenextmap 0" : "mp_endmatch_votenextmap 1");

		return -1.0f;
	});
}

void CMapVoteSystem::StartVote()
{
	if (!g_cvarVoteManagerEnable.Get() || !g_pGameRules)
		return;

	if (m_bIsVoteOngoing || m_bMapChangeScheduled)
		return;

	m_bIsVoteOngoing = true;

	// Select random maps that meet requirements to appear
	std::vector<int> vecPossibleMaps;
	for (int i = 0; i < GetMapListSize(); i++)
		if (GetMapByIndex(i)->IsAvailable())
			vecPossibleMaps.push_back(i);

	bool bHudVote = g_cvarVoteHudEnable.Get();
	int iMaxVoteMaps = g_cvarVoteMaxMaps.Get();
	if (bHudVote)
		iMaxVoteMaps = std::min(iMaxVoteMaps, (int)HUD_VOTE_MAX_MAPS);

	m_iVoteSize = std::min((int)vecPossibleMaps.size(), iMaxVoteMaps);
	bool bAbort = false;
	std::shared_ptr<CMap> pAlternativeMap;

	if (GetForcedNextMap())
	{
		pAlternativeMap = GetForcedNextMap();
		bAbort = true;
		ClientPrintAll(HUD_PRINTTALK, CHAT_PREFIX "The vote was overriden. \x06%s\x01 will be the next map!\n", GetForcedNextMap()->GetName());
		Message("The vote was overriden. \x06%s\x01 will be the next map!\n", GetForcedNextMap()->GetName());
	}
	else if (m_iVoteSize < 2)
	{
		// Reload the current map as a fallback
		// Previously we fell back to game behaviour which could choose a random map in mapgroup, but a crash bug with default map changes was introduced in 2025-05-07 CS2 update
		pAlternativeMap = GetCurrentMap();
		bAbort = true;
		ClientPrintAll(HUD_PRINTTALK, CHAT_PREFIX "Not enough maps available for map vote, aborting! Please have an admin loosen map limits.");
		Message("Not enough maps available for map vote, aborting!\n");
	}

	if (bAbort)
	{
		CTimer::Create(6.0f, TIMERFLAG_MAP, [pAlternativeMap]() {
			if (pAlternativeMap)
				pAlternativeMap->Load();

			return -1.0f;
		});

		// Disable the map vote
		for (int i = 0; i < 10; i++)
		{
			g_pGameRules->m_nEndMatchMapGroupVoteTypes[i] = -1;
			g_pGameRules->m_nEndMatchMapGroupVoteTypes.NetworkStateChanged();

			g_pGameRules->m_nEndMatchMapGroupVoteOptions[i] = -1;
			g_pGameRules->m_nEndMatchMapGroupVoteOptions.NetworkStateChanged();
		}

		m_bIsVoteOngoing = false;
		m_bHudVote = false;
		m_bHudExtendOption = false;
		m_bMapChangeScheduled = true;
		return;
	}

	// Reset the player vote counts as the vote just started
	for (int i = 0; i < MAX_PLAYERS; i++)
		m_arrPlayerVotes[i] = -1;

	// Print all available maps out to console
	for (int i = 0; i < vecPossibleMaps.size(); i++)
	{
		int iPossibleMapIndex = vecPossibleMaps[i];
		Message("The %d-th possible map index %d is %s\n", i, iPossibleMapIndex, GetMapName(iPossibleMapIndex));
	}

	// Seed the randomness for the event
	m_iRandomWinnerShift = rand();

	// Set the maps in the vote: merge nominated and random possible maps
	std::vector<int> vecIncludedMaps = GetNominatedMapsForVote();

	while (vecIncludedMaps.size() < m_iVoteSize && vecPossibleMaps.size() > 0)
	{
		int iMapToAdd = vecPossibleMaps[rand() % vecPossibleMaps.size()];

		// Do we need to add this map? It may have already been included via nomination
		if (std::find(vecIncludedMaps.begin(), vecIncludedMaps.end(), iMapToAdd) == vecIncludedMaps.end())
			vecIncludedMaps.push_back(iMapToAdd);

		std::erase_if(vecPossibleMaps, [iMapToAdd](int i) { return i == iMapToAdd; });
	}

	// Randomly sort the chosen maps
	for (int i = 0; i < 10; i++)
	{
		if (i < m_iVoteSize)
		{
			int iMapToAdd = vecIncludedMaps[rand() % vecIncludedMaps.size()];
			g_pGameRules->m_nEndMatchMapGroupVoteTypes[i] = 0;
			g_pGameRules->m_nEndMatchMapGroupVoteOptions[i] = iMapToAdd;
			std::erase_if(vecIncludedMaps, [iMapToAdd](int i) { return i == iMapToAdd; });
		}
		else
		{
			g_pGameRules->m_nEndMatchMapGroupVoteTypes[i] = -1;
			g_pGameRules->m_nEndMatchMapGroupVoteOptions[i] = -1;
		}

		g_pGameRules->m_nEndMatchMapGroupVoteTypes.NetworkStateChanged();
		g_pGameRules->m_nEndMatchMapGroupVoteOptions.NetworkStateChanged();
	}

	for (int i = 0; i < m_iVoteSize; i++)
	{
		int iMapIndex = g_pGameRules->m_nEndMatchMapGroupVoteOptions[i];
		uint64 iWorkshopId = GetMapByIndex(iMapIndex)->GetWorkshopId();

		Message("The %d-th chosen map index %d is %s\n", i, iMapIndex, GetMapName(iMapIndex));

		// Map migrations need map info ahead of time
		if (iWorkshopId != 0)
			CMapSystemWorkshopDetailsQuery::Create(iWorkshopId);
	}

	if (bHudVote)
	{
		m_bHudVote = true;
		// The 6th option is "keep the current map" rather than a real time extension.
		// cs2kz forces mp_timelimit to 1500, so extending the clock would be undone.
		m_bHudExtendOption = true;

		m_iHudVoteTimeLeft = (int)g_cvarVoteHudDuration.Get();
		CreateHudVote();
		m_pHudVoteTimer = CTimer::Create(1.0f, TIMERFLAG_MAP, []() {
			return g_pMapVoteSystem->HudVoteTick();
		});

		return;
	}

	static ConVarRefAbstract mp_endmatch_votenextleveltime("mp_endmatch_votenextleveltime");
	static ConVarRefAbstract mp_match_restart_delay("mp_match_restart_delay");

	// Game logic seems to be higher value wins
	float flVoteTime = std::max(mp_endmatch_votenextleveltime.GetFloat(), mp_match_restart_delay.GetFloat());

	// But it's also always 3 seconds off
	flVoteTime = flVoteTime - 3.0f;

	CTimer::Create(flVoteTime, TIMERFLAG_MAP, []() {
		g_pMapVoteSystem->FinishVote();
		return -1.0;
	});
}

int CMapVoteSystem::GetVoteOptionCount()
{
	return m_iVoteSize + (m_bHudExtendOption ? 1 : 0);
}

void CMapVoteSystem::CreateHudVote()
{
	m_hHudLayout = CCSCustomHudLayout::Create("cs2fixes/vote");
	if (!m_hHudLayout.Get())
	{
		Message("Failed to create the HUD vote layout!\n");
		return;
	}

	m_hHudLayout->SetClickCallback([](CCSPlayerController* pController, CCSCustomHudLayout* pHud, const std::string& sButtonId) {
		if (!pController || !g_pMapVoteSystem)
			return;

		if (sButtonId.compare(0, 8, "vote_row") != 0 || sButtonId.size() <= 8)
			return;

		int iOption = sButtonId[8] - '0';
		g_pMapVoteSystem->RegisterPlayerVote(pController->GetPlayerSlot(), iOption);
	});

	UpdateHudVote();
}

void CMapVoteSystem::DestroyHudVote()
{
	m_bHudVote = false;
	m_bHudExtendOption = false;
	m_pHudVoteTimer.reset();

	CCSCustomHudLayout* pHud = m_hHudLayout.Get();
	if (!pHud)
		return;

	if (GetGlobals())
	{
		for (int i = 0; i < GetGlobals()->maxClients; i++)
		{
			auto pController = CCSPlayerController::FromSlot(i);
			if (!pController || !pController->IsConnected())
				continue;

			pHud->SetHasClass("VotePanel", "hidden", true, pController);
			pHud->SetInputCaptureEnabled(false, pController);
		}
	}

	pHud->Remove();
	m_hHudLayout = nullptr;
}

void CMapVoteSystem::UpdateHudVote()
{
	if (!m_hHudLayout.Get() || !g_pGameRules || !GetGlobals())
		return;

	CCSCustomHudLayout* pHud = m_hHudLayout.Get();
	int iOptionCount = GetVoteOptionCount();
	int iExtendOption = m_bHudExtendOption ? m_iVoteSize : -1;

	int arrVotes[10] = {0};
	int iCastCount = 0;
	for (int i = 0; i < GetGlobals()->maxClients; i++)
	{
		auto pController = CCSPlayerController::FromSlot(i);
		int iVote = m_arrPlayerVotes[i];
		if (pController && pController->IsConnected() && iVote >= 0 && iVote < iOptionCount)
		{
			arrVotes[iVote]++;
			iCastCount++;
		}
	}

	std::string sTimeLeft = std::to_string(m_iHudVoteTimeLeft);
	std::string sCastCount = std::to_string(iCastCount);

	for (int i = 0; i < GetGlobals()->maxClients; i++)
	{
		auto pController = CCSPlayerController::FromSlot(i);
		if (!pController || !pController->IsConnected())
			continue;

		pHud->SetDialogVariableString("VoteTimeLeft", "VoteTimeLeft", sTimeLeft, pController);
		pHud->SetDialogVariableString("VoteCast", "VoteCast", sCastCount, pController);
		pHud->SetHasClass("VotePanel", "hidden", false, pController);
		pHud->SetInputCaptureEnabled(true, pController);

		for (int r = 0; r < HUD_VOTE_MAX_OPTIONS; r++)
		{
			std::string sRowId = "vote_row" + std::to_string(r);
			bool bShown = r < iOptionCount;
			pHud->SetHasClass(sRowId, "hidden", !bShown, pController);
			if (!bShown)
				continue;

			std::string sName;
			std::string sCn;
			std::string sTag;

			if (r == iExtendOption)
			{
				sName = kHudTextExtend;
				sCn = kHudTextDash;
				sTag = kHudTextDash;
			}
			else
			{
				int iMapIndex = g_pGameRules->m_nEndMatchMapGroupVoteOptions[r];
				auto pMap = GetMapByIndex(iMapIndex);
				sName = pMap ? pMap->GetName() : "?";
				sCn = (pMap && pMap->GetCnName()[0]) ? pMap->GetCnName() : kHudTextUnset;
				sTag = (pMap && pMap->GetTag()[0]) ? pMap->GetTag() : kHudTextUnset;
			}

			pHud->SetDialogVariableString("VoteRowName" + std::to_string(r), "VoteRowName", sName, pController);
			pHud->SetDialogVariableString("VoteRowCn" + std::to_string(r), "VoteRowCn", sCn, pController);
			pHud->SetDialogVariableString("VoteRowTag" + std::to_string(r), "VoteRowTag", sTag, pController);
			pHud->SetDialogVariableString("VoteRowCount" + std::to_string(r), "VoteRowCount", std::to_string(arrVotes[r]) + kHudTextVotesSuffix, pController);
			pHud->SetHasClass(sRowId, "voted", m_arrPlayerVotes[i] == r, pController);
		}
	}
}

float CMapVoteSystem::HudVoteTick()
{
	if (!m_bHudVote)
		return -1.0f;

	if (!m_bIsVoteOngoing)
	{
		DestroyHudVote();
		return -1.0f;
	}

	if (!m_hHudLayout.Get())
	{
		FinishVote();
		return -1.0f;
	}

	if (m_iHudVoteTimeLeft > 0)
		m_iHudVoteTimeLeft--;

	if (m_iHudVoteTimeLeft <= 0)
	{
		FinishVote();
		return -1.0f;
	}

	UpdateHudVote();
	return 1.0f;
}

void CMapVoteSystem::OnMatchEndIntermission()
{
	if (!g_cvarVoteManagerEnable.Get() || !g_pGameRules)
		return;

	if (m_bMapChangeScheduled || m_bIsVoteOngoing)
		return;

	m_bHudVoteStartedByIntermission = true;
	m_bIntermissionStarted = true;
	StartVote();
}

int CMapVoteSystem::GetTotalNominations(int iMapIndex)
{
	int iNumNominations = 0;

	if (!GetGlobals())
		return iNumNominations;

	for (int i = 0; i < GetGlobals()->maxClients; i++)
	{
		auto pController = CCSPlayerController::FromSlot(i);
		if (pController && pController->IsConnected() && m_arrPlayerNominations[i] == iMapIndex)
			iNumNominations++;
	}
	return iNumNominations;
}

void CMapVoteSystem::FinishVote()
{
	if (!m_bIsVoteOngoing || !g_pGameRules)
		return;

	// Clean up the ongoing voting state and variables
	m_bIsVoteOngoing = false;

	bool bWasHudVote = m_bHudVote;
	bool bIsExtendOption = m_bHudExtendOption;
	int iExtendVoteIndex = bIsExtendOption ? m_iVoteSize : -1;

	// Get the winning map
	bool bIsNextMapVoted = UpdateWinningMap();
	int iNextMapVoteIndex = WinningMapIndex();
	char buffer[256];

	if (bIsExtendOption && iNextMapVoteIndex == iExtendVoteIndex)
	{
		V_snprintf(buffer, sizeof(buffer), "The vote has ended. The current map will be kept!\n");
		ClientPrintAll(HUD_PRINTTALK, buffer);
		Message(buffer);

		if (GetGlobals())
		{
			int arrMapVotes[10] = {0};
			Message("Map vote result --- total votes per option:\n");
			for (int i = 0; i < GetGlobals()->maxClients; i++)
			{
				auto pController = CCSPlayerController::FromSlot(i);
				int iPlayerVotedIndex = m_arrPlayerVotes[i];
				if (pController && pController->IsConnected() && iPlayerVotedIndex >= 0)
					arrMapVotes[iPlayerVotedIndex]++;
			}
			for (int i = 0; i < GetVoteOptionCount(); i++)
				Message("- option %i got %d votes\n", i, arrMapVotes[i]);
		}

		// If the vote was started at the end of the match, keeping the current map
		// means restarting it (otherwise the match would stay at its time limit).
		if (m_bHudVoteStartedByIntermission)
		{
			auto pCurrentMap = GetCurrentMap();
			m_bMapChangeScheduled = true;
			CTimer::Create(1.0f, TIMERFLAG_MAP, [pCurrentMap]() {
				if (pCurrentMap)
					pCurrentMap->Load();
				return -1.0f;
			});
		}

		if (bWasHudVote)
			DestroyHudVote();

		return;
	}

	if (iNextMapVoteIndex == -1)
	{
		Panic("Failed to count map votes, file a bug\n");
		iNextMapVoteIndex = 0;
	}

	std::shared_ptr<CMap> pNextMap = GetMapByIndex(g_pGameRules->m_nEndMatchMapGroupVoteOptions[iNextMapVoteIndex]);
	g_pGameRules->m_nEndMatchMapVoteWinner = iNextMapVoteIndex;

	// Print out the map we're changing to
	if (bIsNextMapVoted)
		V_snprintf(buffer, sizeof(buffer), "The vote has ended. \x06%s\x01 will be the next map!\n", pNextMap->GetName());
	else
		V_snprintf(buffer, sizeof(buffer), "No map was chosen. \x06%s\x01 will be the next map!\n", pNextMap->GetName());

	ClientPrintAll(HUD_PRINTTALK, buffer);
	Message(buffer);

	// Print vote result information: how many votes did each map get?
	if (GetGlobals())
	{
		int arrMapVotes[10] = {0};
		Message("Map vote result --- total votes per map:\n");
		for (int i = 0; i < GetGlobals()->maxClients; i++)
		{
			auto pController = CCSPlayerController::FromSlot(i);
			int iPlayerVotedIndex = m_arrPlayerVotes[i];
			if (pController && pController->IsConnected() && iPlayerVotedIndex >= 0)
				arrMapVotes[iPlayerVotedIndex]++;
		}
		for (int i = 0; i < m_iVoteSize; i++)
		{
			int iMapIndex = g_pGameRules->m_nEndMatchMapGroupVoteOptions[i];
			Message("- %s got %d votes\n", GetMapName(iMapIndex), arrMapVotes[i]);
		}
	}

	// Wait a second and force-change the map
	if (bWasHudVote)
		DestroyHudVote();

	m_bMapChangeScheduled = true;

	CTimer::Create(1.0, TIMERFLAG_MAP, [pNextMap]() {
		pNextMap->Load();
		return -1.0f;
	});
}

bool CMapVoteSystem::RegisterPlayerVote(CPlayerSlot iPlayerSlot, int iVoteOption)
{
	CCSPlayerController* pController = CCSPlayerController::FromSlot(iPlayerSlot);
	if (!pController || !m_bIsVoteOngoing || !g_pGameRules) return false;
	if (iVoteOption < 0 || iVoteOption >= GetVoteOptionCount()) return false;

	// Filter out votes on invalid maps
	bool bExtendVote = m_bHudExtendOption && iVoteOption == m_iVoteSize;
	int iMapIndexToVote = -1;
	if (!bExtendVote)
	{
		iMapIndexToVote = g_pGameRules->m_nEndMatchMapGroupVoteOptions[iVoteOption];
		if (iMapIndexToVote < 0 || iMapIndexToVote >= GetMapListSize()) return false;
	}

	// Set the vote for the player
	int iSlot = pController->GetPlayerSlot();
	m_arrPlayerVotes[iSlot] = iVoteOption;

	if (bExtendVote)
		Message("Adding extend vote for player %s (slot %i).\n", pController->GetPlayerName(), iSlot);
	else
		Message("Adding vote to map %i (%s) for player %s (slot %i).\n", iVoteOption, GetMapName(iMapIndexToVote), pController->GetPlayerName(), iSlot);

	// Update the winning map for every player vote
	UpdateWinningMap();

	if (m_bHudVote)
		UpdateHudVote();

	return true;
}

bool CMapVoteSystem::UpdateWinningMap()
{
	int iWinningMapIndex = WinningMapIndex();
	if (iWinningMapIndex >= 0 && iWinningMapIndex < m_iVoteSize && g_pGameRules)
	{
		g_pGameRules->m_nEndMatchMapVoteWinner = iWinningMapIndex;
		return true;
	}
	return false;
}

int CMapVoteSystem::WinningMapIndex()
{
	if (!GetGlobals())
		return -1;

	// Count the votes of every player
	int arrMapVotes[10] = {0};
	for (int i = 0; i < GetGlobals()->maxClients; i++)
	{
		auto pController = CCSPlayerController::FromSlot(i);
		if (pController && pController->IsConnected() && m_arrPlayerVotes[i] >= 0)
			arrMapVotes[m_arrPlayerVotes[i]]++;
	}

	// Identify the max. number of votes
	int iMaxVotes = 0;
	for (int i = 0; i < GetVoteOptionCount(); i++)
		iMaxVotes = (arrMapVotes[i] > iMaxVotes) ? arrMapVotes[i] : iMaxVotes;

	// Identify how many maps are tied with the max number of votes
	int iMapsWithMaxVotes = 0;
	for (int i = 0; i < GetVoteOptionCount(); i++)
		if (arrMapVotes[i] == iMaxVotes) iMapsWithMaxVotes++;

	// Break ties: 'random' map with the most votes
	int iWinningMapTieBreak = m_iRandomWinnerShift % iMapsWithMaxVotes;
	int iWinningMapCount = 0;
	for (int i = 0; i < GetVoteOptionCount(); i++)
	{
		if (arrMapVotes[i] == iMaxVotes)
		{
			if (iWinningMapCount == iWinningMapTieBreak) return i;
			iWinningMapCount++;
		}
	}
	return -1;
}

std::unordered_map<int, int> CMapVoteSystem::GetNominatedMaps()
{
	std::unordered_map<int, int> mapNominatedMaps;

	if (!GetGlobals())
		return mapNominatedMaps;

	for (int i = 0; i < GetGlobals()->maxClients; i++)
	{
		CCSPlayerController* pController = CCSPlayerController::FromSlot(i);
		int iNominatedMapIndex = m_arrPlayerNominations[i];

		// Introduce nominated map indexes and count the total number
		if (iNominatedMapIndex != -1 && pController && pController->IsConnected() && GetMapByIndex(iNominatedMapIndex)->IsAvailable())
			++mapNominatedMaps[iNominatedMapIndex];
	}

	return mapNominatedMaps;
}

std::vector<int> CMapVoteSystem::GetNominatedMapsForVote()
{
	std::unordered_map<int, int> mapOriginalNominatedMaps = GetNominatedMaps();		  // Original nominations map
	std::unordered_map<int, int> mapAvailableNominatedMaps(mapOriginalNominatedMaps); // A copy of the map that we can remove from without worry
	std::vector<int> vecTiedNominations;											  // Nominations with tied nom counts
	std::vector<int> vecChosenNominatedMaps;										  // Final vector of chosen nominations
	int iMapsToIncludeInNominate = std::min({(int)mapOriginalNominatedMaps.size(), g_cvarVoteMaxNominations.Get(), g_cvarVoteMaxMaps.Get()});
	int iMostNominations = 0;
	auto rng = std::default_random_engine{std::random_device{}()};

	// Select top maps by number of nominations
	while (vecChosenNominatedMaps.size() < iMapsToIncludeInNominate)
	{
		if (vecTiedNominations.size() == 0)
		{
			// Find highest nomination count
			iMostNominations = std::max_element(
								   mapAvailableNominatedMaps.begin(), mapAvailableNominatedMaps.end(),
								   [](const std::pair<int, int>& p1, const std::pair<int, int>& p2) {
									   return p1.second < p2.second;
								   })
								   ->second;

			// Copy the most nominated maps to a new vector
			for (auto pair : mapAvailableNominatedMaps)
				if (pair.second == iMostNominations)
					vecTiedNominations.push_back(pair.first);

			// Randomize the vector order
			std::ranges::shuffle(vecTiedNominations, rng);
		}

		// Pick map from front of vector, and remove from both sources
		vecChosenNominatedMaps.push_back(vecTiedNominations.front());
		mapAvailableNominatedMaps.erase(vecTiedNominations.front());
		vecTiedNominations.erase(vecTiedNominations.begin());
	}

	if (!GetGlobals())
		return vecChosenNominatedMaps;

	// Notify nomination owners about the state of their nominations
	for (int i = 0; i < GetGlobals()->maxClients; i++)
	{
		int iNominatedMapIndex = m_arrPlayerNominations[i];
		CCSPlayerController* pController = CCSPlayerController::FromSlot(i);

		if (!pController || !pController->IsConnected())
			continue;

		// Ignore unset nominations (negative index)
		if (iNominatedMapIndex < 0)
			continue;

		int iNominations = mapOriginalNominatedMaps[iNominatedMapIndex];
		// At this point, iMostNominations represents nomination count of last map to make the map vote
		int iNominationsNeeded = iMostNominations - iNominations;

		// Bad RNG, needed 1 more for guaranteed selection then
		if (iNominationsNeeded == 0)
			iNominationsNeeded = 1;

		if (std::find(vecChosenNominatedMaps.begin(), vecChosenNominatedMaps.end(), iNominatedMapIndex) != vecChosenNominatedMaps.end())
			ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Your \x06%s\x01 nomination made it to the map vote with \x06%i nomination%s\x01.", GetMapName(iNominatedMapIndex), iNominations, iNominations > 1 ? "s" : "");
		else
			ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Your \x06%s\x01 nomination failed to make the map vote, it needed \x06%i more nomination%s\x01 for a total of \x06%i nominations\x01.",
						GetMapName(iNominatedMapIndex), iNominationsNeeded, iNominationsNeeded > 1 ? "s" : "", iNominations + iNominationsNeeded);
	}

	return vecChosenNominatedMaps;
}

std::vector<std::shared_ptr<CMap>> CMapVoteSystem::GetMapsFromSubstring(const char* pszMapSubstring)
{
	std::vector<std::shared_ptr<CMap>> vecMaps;

	for (auto pMap : GetMapList())
		if (V_stristr(pMap->GetName(), pszMapSubstring))
			vecMaps.push_back(pMap);

	return vecMaps;
}

void CMapVoteSystem::HandlePlayerMapLookup(CCSPlayerController* pController, std::string strMapSubstring, bool bAdmin, QueryCallback_t callbackSuccess)
{
	strMapSubstring = StringToLower(strMapSubstring);
	const char* pszMapSubstring = strMapSubstring.c_str();
	auto vecFoundMaps = GetMapsFromSubstring(pszMapSubstring);

	// Don't list disabled maps in non-admin commands
	if (!bAdmin)
	{
		auto iterator = vecFoundMaps.begin();

		while (iterator != vecFoundMaps.end())
		{
			// Only erase if vector has multiple elements, so we can still give "map disabled" output in single-match scenarios
			if (!(*iterator)->IsEnabled() && vecFoundMaps.size() > 1)
				vecFoundMaps.erase(iterator);
			else
				iterator++;
		}
	}

	if (vecFoundMaps.size() > 0)
	{
		if (vecFoundMaps.size() > 1)
		{
			// If we have an exact match here, just use that
			for (auto pMap : vecFoundMaps)
			{
				if (!V_strcmp(pMap->GetName(), pszMapSubstring))
				{
					callbackSuccess(pMap, pController);
					return;
				}
			}

			ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Multiple maps matched \x06%s\x01, try being more specific:", pszMapSubstring);

			for (int i = 0; i < vecFoundMaps.size() && i < 5; i++)
				ClientPrint(pController, HUD_PRINTTALK, "- %s", vecFoundMaps[i]->GetName());
		}
		else
		{
			callbackSuccess(vecFoundMaps[0], pController);
		}

		return;
	}

	if (bAdmin)
	{
		uint64 iWorkshopId = V_StringToUint64(pszMapSubstring, 0, NULL, NULL, PARSING_FLAG_SKIP_WARNING);

		// Check if input is numeric (workshop ID)
		if (iWorkshopId != 0)
		{
			CMapSystemWorkshopDetailsQuery::Create(iWorkshopId, pController, callbackSuccess);
			return;
		}

		if (g_pEngineServer2->IsMapValid(pszMapSubstring))
		{
			callbackSuccess(std::make_shared<CMap>(pszMapSubstring, 0), pController);
			return;
		}
	}

	ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Failed to find a map matching \x06%s\x01.", pszMapSubstring);
}

void CMapVoteSystem::ClearPlayerInfo(int iSlot)
{
	if (!g_cvarVoteManagerEnable.Get())
		return;

	m_arrPlayerNominations[iSlot] = -1;
	m_arrPlayerVotes[iSlot] = -1;
}

std::shared_ptr<CMap> CMapVoteSystem::GetMapFromString(const char* pszMapString)
{
	for (auto pMap : m_vecMapList)
		if (!V_strcasecmp(pMap->GetName(), pszMapString))
			return pMap;

	return nullptr;
}

std::shared_ptr<CGroup> CMapVoteSystem::GetGroupFromString(const char* pszName)
{
	for (int i = 0; i < m_vecGroups.size(); i++)
		if (!V_strcmp(m_vecGroups[i]->GetName(), pszName))
			return m_vecGroups[i];

	return nullptr;
}

void CMapVoteSystem::AttemptNomination(CCSPlayerController* pController, const char* pszMapSubstring)
{
	int iSlot = pController->GetPlayerSlot();

	if (!GetGlobals())
		return;

	if (g_cvarVoteMaxNominations.Get() == 0)
	{
		ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Nominations are currently disabled.");
		return;
	}

	if (GetForcedNextMap())
	{
		ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Nominations are disabled because the next map has been forced to \x06%s\x01.", GetForcedNextMap()->GetName());
		return;
	}

	if (IsVoteOngoing())
	{
		ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Nominations are disabled because the vote has already started.");
		return;
	}

	if (pszMapSubstring[0] == '\0')
	{
		if (m_arrPlayerNominations[iSlot] != -1)
		{
			ClearPlayerInfo(iSlot);
			ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Your nomination was reset.");
		}
		else
		{
			PrintMapList(pController);
		}

		return;
	}

	g_pMapVoteSystem->HandlePlayerMapLookup(pController, pszMapSubstring, false, [](std::shared_ptr<CMap> pMap, CCSPlayerController* pController) {
		int iPlayerCount = g_playerManager->GetOnlinePlayerCount(false);
		int iMapIndex = g_pMapVoteSystem->GetMapInfoByIdentifiers(pMap->GetName(), pMap->GetWorkshopId()).first;

		int iSlot = pController->GetPlayerSlot();
		ZEPlayer* pPlayer = g_playerManager->GetPlayer(iSlot);

		if (!pMap->IsEnabled())
		{
			ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Cannot nominate \x06%s\x01 because it's disabled.", pMap->GetName());
			return;
		}

		if (*pMap == *g_pMapVoteSystem->GetCurrentMap())
		{
			ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Cannot nominate \x06%s\x01 because it's already the current map!", pMap->GetName());
			return;
		}

		if (pMap->GetCooldown()->IsOnCooldown())
		{
			ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Cannot nominate \x06%s\x01 because it's on a %s cooldown.", pMap->GetName(), pMap->GetCooldownText(false).c_str());
			return;
		}

		if (iPlayerCount < pMap->GetMinPlayers())
		{
			ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Cannot nominate \x06%s\x01 because it needs %i more players.", pMap->GetName(), pMap->GetMinPlayers() - iPlayerCount);
			return;
		}

		if (iPlayerCount > pMap->GetMaxPlayers())
		{
			ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Cannot nominate \x06%s\x01 because it needs %i less players.", pMap->GetName(), iPlayerCount - pMap->GetMaxPlayers());
			return;
		}

		if (pPlayer->GetNominateTime() + 60.0f > GetGlobals()->curtime)
		{
			int iRemainingTime = (int)(pPlayer->GetNominateTime() + 60.0f - GetGlobals()->curtime);
			ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Wait %i seconds before you can nominate again.", iRemainingTime);
			return;
		}

		g_pMapVoteSystem->SetPlayerNomination(iSlot, iMapIndex);
		int iNominations = g_pMapVoteSystem->GetTotalNominations(iMapIndex);

		ClientPrintAll(HUD_PRINTTALK, CHAT_PREFIX "\x06%s \x01was nominated by %s. It now has %d nomination%s.", pMap->GetName(), pController->GetPlayerName(), iNominations, iNominations > 1 ? "s" : "");
		pPlayer->SetNominateTime(GetGlobals()->curtime);
	});
}

void CMapVoteSystem::PrintMapList(CCSPlayerController* pController)
{
	std::vector<std::shared_ptr<CMap>> vecSortedMaps;
	int iPlayerCount = g_playerManager->GetOnlinePlayerCount(false);

	for (auto pMap : m_vecMapList)
		if (pMap->IsEnabled())
			vecSortedMaps.push_back(pMap);

	std::sort(vecSortedMaps.begin(), vecSortedMaps.end(), [](auto left, auto right) {
		return V_strcasecmp(right->GetName(), left->GetName()) > 0;
	});

	ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "The list of all maps will be shown in console.");
	ClientPrint(pController, HUD_PRINTCONSOLE, "The list of all maps is:");

	for (auto pMap : vecSortedMaps)
	{
		const char* name = pMap->GetName();
		int minPlayers = pMap->GetMinPlayers();
		int maxPlayers = pMap->GetMaxPlayers();

		if (*pMap == *GetCurrentMap())
			ClientPrint(pController, HUD_PRINTCONSOLE, "- %s - Current Map", name);
		else if (pMap->GetCooldown()->IsOnCooldown())
			ClientPrint(pController, HUD_PRINTCONSOLE, "- %s - Cooldown: %s", name, pMap->GetCooldownText(true).c_str());
		else if (iPlayerCount < minPlayers)
			ClientPrint(pController, HUD_PRINTCONSOLE, "- %s - +%d Players", name, minPlayers - iPlayerCount);
		else if (iPlayerCount > maxPlayers)
			ClientPrint(pController, HUD_PRINTCONSOLE, "- %s - -%d Players", name, iPlayerCount - maxPlayers);
		else
			ClientPrint(pController, HUD_PRINTCONSOLE, "- %s", name);
	}
}

void CMapVoteSystem::ForceNextMap(CCSPlayerController* pController, const char* pszMapSubstring)
{
	if (m_bIntermissionStarted)
	{
		ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Cannot force next map because the map vote has already started!");
		return;
	}

	if (pszMapSubstring[0] == '\0')
	{
		if (!GetForcedNextMap())
		{
			ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "There is no next map to reset!");
		}
		else
		{
			ClientPrintAll(HUD_PRINTTALK, CHAT_PREFIX "\x06%s \x01is no longer the forced next map.\n", GetForcedNextMap()->GetName());
			SetForcedNextMap(nullptr);
		}

		return;
	}

	g_pMapVoteSystem->HandlePlayerMapLookup(pController, pszMapSubstring, true, [](std::shared_ptr<CMap> pMap, CCSPlayerController* pController) {
		if (g_pMapVoteSystem->GetForcedNextMap() && *pMap == *g_pMapVoteSystem->GetForcedNextMap())
		{
			ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "\x06%s\x01 is already the next map!", g_pMapVoteSystem->GetForcedNextMap()->GetName());
			return;
		}

		// Map migrations need map info ahead of time
		if (pMap->GetWorkshopId() != 0)
			CMapSystemWorkshopDetailsQuery::Create(pMap->GetWorkshopId());

		g_pMapVoteSystem->SetForcedNextMap(pMap);
		ClientPrintAll(HUD_PRINTTALK, CHAT_PREFIX "\x06%s \x01has been forced as the next map.\n", g_pMapVoteSystem->GetForcedNextMap()->GetName());
	});
}

void CMapVoteSystem::PrintDownloadProgress()
{
	if (GetDownloadQueueSize() == 0 || !GetSteamUGC())
		return;

	uint64 iBytesDownloaded = 0;
	uint64 iTotalBytes = 0;

	if (!GetSteamUGC()->GetItemDownloadInfo(m_DownloadQueue.front(), &iBytesDownloaded, &iTotalBytes) || !iTotalBytes)
		return;

	double flMBDownloaded = (double)iBytesDownloaded / 1024 / 1024;
	double flTotalMB = (double)iTotalBytes / 1024 / 1024;

	double flProgress = (double)iBytesDownloaded / (double)iTotalBytes;
	flProgress *= 100.f;

	Message("Downloading map %lli: %.2f/%.2f MB (%.2f%%)\n", m_DownloadQueue.front(), flMBDownloaded, flTotalMB, flProgress);
}

void CMapVoteSystem::OnMapDownloaded(DownloadItemResult_t* pResult)
{
	if (m_DownloadQueue.empty() || m_DownloadQueue.front() != pResult->m_nPublishedFileId)
		return;

	// This result is also used for some kind of rate limiting, back off for a while then retry download
	if (pResult->m_eResult == k_EResultNoConnection)
	{
		Message("Addon %llu download failed with status code 3, retrying in 5 minutes\n", m_DownloadQueue.front());
		StartMapDownload(300.0f);
		return;
	}

	if (pResult->m_eResult != k_EResultOK)
		Message("Addon %llu download failed with status code %i, skipping\n", pResult->m_nPublishedFileId, pResult->m_eResult);

	m_DownloadQueue.pop_front();

	// Go slowly, try to avoid the rate limit because it can break required on-demand downloads elsewhere
	StartMapDownload(30.0f);
}

void CMapVoteSystem::QueueMapDownload(PublishedFileId_t iWorkshopId)
{
	if (std::find(m_DownloadQueue.begin(), m_DownloadQueue.end(), iWorkshopId) != m_DownloadQueue.end())
		return;

	m_DownloadQueue.push_back(iWorkshopId);

	if (m_DownloadQueue.front() == iWorkshopId)
		StartMapDownload();
}

void CMapVoteSystem::StartMapDownload(float flDelay)
{
	if (auto pTimer = m_pDownloadTimer.lock())
		pTimer->Cancel();

	if (m_DownloadQueue.empty())
		return;

	PublishedFileId_t workshopID = m_DownloadQueue.front();

	m_pDownloadTimer = CTimer::Create(flDelay, TIMERFLAG_NONE, [workshopID]() {
		if (!GetSteamUGC() || !GetSteamUGC()->DownloadItem(workshopID, false))
		{
			Message("Addon %llu download failed to start, retrying\n", workshopID);
			return 30.0f;
		}

		return -1.0f;
	});
}

// ==== Workshop collection map pool ====
// Fetches every child of the configured workshop collection, then resolves their
// titles in batches so the map pool can be built from the collection alone.
class CMapCollectionQuery;
static std::vector<std::shared_ptr<CMapCollectionQuery>> g_vecCollectionQueries;

class CMapCollectionQuery : public std::enable_shared_from_this<CMapCollectionQuery>
{
public:
	static void Start(uint64 iCollectionId, int iAttempt = 1);
	void OnCollectionQueryCompleted(SteamUGCQueryCompleted_t* pCompletedQuery, bool bFailed);
	void OnBatchQueryCompleted(SteamUGCQueryCompleted_t* pCompletedQuery, bool bFailed);

private:
	CMapCollectionQuery(UGCQueryHandle_t hQuery, uint64 iCollectionId, int iAttempt) : m_hQuery(hQuery), m_iCollectionId(iCollectionId), m_iAttempt(iAttempt) {}

	void ReleaseCurrentQuery()
	{
		if (m_hQuery != k_UGCQueryHandleInvalid && GetSteamUGC())
			GetSteamUGC()->ReleaseQueryUGCRequest(m_hQuery);
		m_hQuery = k_UGCQueryHandleInvalid;
	}

	void Finish(bool bSucceeded);

	void RequestNextBatch();

	UGCQueryHandle_t m_hQuery;
	CCallResult<CMapCollectionQuery, SteamUGCQueryCompleted_t> m_CallResult;
	uint64 m_iCollectionId;
	std::vector<PublishedFileId_t> m_vecChildren;
	std::vector<std::pair<std::string, uint64>> m_vecMaps;
	size_t m_iOffset = 0;
	uint32 m_iBatchCount = 0;
	int m_iAttempt = 1;
};

void CMapCollectionQuery::Start(uint64 iCollectionId, int iAttempt)
{
	if (!GetSteamUGC())
	{
		Message("Steam UGC is unavailable, cannot load workshop collection %llu\n", iCollectionId);
		return;
	}

	g_vecCollectionQueries.clear();

	PublishedFileId_t iCollection = iCollectionId;
	UGCQueryHandle_t hQuery = GetSteamUGC()->CreateQueryUGCDetailsRequest(&iCollection, 1);

	if (hQuery == k_UGCQueryHandleInvalid)
	{
		Message("Failed to create workshop collection query for %llu\n", iCollectionId);
		return;
	}

	GetSteamUGC()->SetAllowCachedResponse(hQuery, 0);
	GetSteamUGC()->SetReturnChildren(hQuery, true);
	SteamAPICall_t hCall = GetSteamUGC()->SendQueryUGCRequest(hQuery);

	if (hCall == k_uAPICallInvalid)
	{
		GetSteamUGC()->ReleaseQueryUGCRequest(hQuery);
		Message("Failed to send workshop collection query for %llu\n", iCollectionId);
		return;
	}

	auto pQuery = std::shared_ptr<CMapCollectionQuery>(new CMapCollectionQuery(hQuery, iCollectionId, iAttempt));
	g_vecCollectionQueries.push_back(pQuery);
	pQuery->m_CallResult.Set(hCall, pQuery.get(), &CMapCollectionQuery::OnCollectionQueryCompleted);
	Message("Loading map pool from workshop collection %llu...\n", iCollectionId);
}

void CMapCollectionQuery::OnCollectionQueryCompleted(SteamUGCQueryCompleted_t* pCompletedQuery, bool bFailed)
{
	if (bFailed || !pCompletedQuery || pCompletedQuery->m_eResult != k_EResultOK || !GetSteamUGC())
	{
		Finish(false);
		return;
	}

	SteamUGCDetails_t details;
	const bool bGotDetail = GetSteamUGC()->GetQueryUGCResult(m_hQuery, 0, &details);

	if (pCompletedQuery->m_unNumResultsReturned < 1 || !bGotDetail || details.m_unNumChildren == 0)
	{
		Finish(false);
		return;
	}

	std::vector<PublishedFileId_t> children(details.m_unNumChildren);

	if (!GetSteamUGC()->GetQueryUGCChildren(m_hQuery, 0, children.data(), (uint32)children.size()))
	{
		Finish(false);
		return;
	}

	ReleaseCurrentQuery();
	m_vecChildren = std::move(children);
	RequestNextBatch();
}

void CMapCollectionQuery::RequestNextBatch()
{
	static constexpr size_t BATCH_SIZE = 100;

	const size_t iRemaining = m_vecChildren.size() - m_iOffset;

	if (iRemaining == 0)
	{
		Finish(true);
		return;
	}

	const size_t iCount = iRemaining < BATCH_SIZE ? iRemaining : BATCH_SIZE;
	UGCQueryHandle_t hQuery = GetSteamUGC()->CreateQueryUGCDetailsRequest(m_vecChildren.data() + m_iOffset, (uint32)iCount);

	if (hQuery == k_UGCQueryHandleInvalid)
	{
		Finish(false);
		return;
	}

	GetSteamUGC()->SetAllowCachedResponse(hQuery, 0);
	SteamAPICall_t hCall = GetSteamUGC()->SendQueryUGCRequest(hQuery);

	if (hCall == k_uAPICallInvalid)
	{
		GetSteamUGC()->ReleaseQueryUGCRequest(hQuery);
		Finish(false);
		return;
	}

	m_hQuery = hQuery;
	m_iBatchCount = (uint32)iCount;
	m_CallResult.Set(hCall, this, &CMapCollectionQuery::OnBatchQueryCompleted);
}

void CMapCollectionQuery::OnBatchQueryCompleted(SteamUGCQueryCompleted_t* pCompletedQuery, bool bFailed)
{
	if (bFailed || !pCompletedQuery || pCompletedQuery->m_eResult != k_EResultOK || !GetSteamUGC())
	{
		Finish(false);
		return;
	}

	for (uint32 i = 0; i < pCompletedQuery->m_unNumResultsReturned; i++)
	{
		SteamUGCDetails_t details;

		if (!GetSteamUGC()->GetQueryUGCResult(m_hQuery, i, &details) || details.m_eResult != k_EResultOK)
			continue;

		if (details.m_nConsumerAppID != 730 || details.m_eFileType != k_EWorkshopFileTypeCommunity)
			continue;

		m_vecMaps.emplace_back(std::string(details.m_rgchTitle), (uint64)details.m_nPublishedFileId);
	}

	ReleaseCurrentQuery();
	m_iOffset += m_iBatchCount;
	RequestNextBatch();
}

void CMapCollectionQuery::Finish(bool bSucceeded)
{

	// Steam UGC can transiently fail (result=2) right after server start; retry a few times.
	if (!bSucceeded && m_iAttempt < 4)
	{
		const uint64 iRetryCollection = m_iCollectionId;
		const int iAttempt = m_iAttempt;
		CTimer::Create(20.0f, TIMERFLAG_NONE, [iRetryCollection, iAttempt]() {
			Message("Retrying workshop collection %llu...\n", iRetryCollection);
			CMapCollectionQuery::Start(iRetryCollection, iAttempt + 1);
			return -1.0f;
		});
		return;
	}
	if (bSucceeded)
	{
		g_pMapVoteSystem->ApplyCollectionMapList(m_vecMaps, true);
	}
	else
	{
		Message("Failed to load workshop collection %llu, map list stays empty\n", m_iCollectionId);
		g_pMapVoteSystem->ApplyCollectionMapList(m_vecMaps, false);
	}
}

// Workshop titles carry decorations (e.g. "mg_kegs_course [MG]"), while the map name the
// engine loads is the maps/<name>.vpk entry inside the workshop VPK. Resolve that name so
// the vote list shows the real map name instead of the workshop title.
static bool ResolveWorkshopMapName(uint64 iWorkshopId, std::string& strOutName)
{
	if (!iWorkshopId || !GetSteamUGC())
		return false;

	char szFolder[MAX_PATH];
	uint64 iSizeOnDisk = 0;
	uint32 iTimeStamp = 0;
	if (!GetSteamUGC()->GetItemInstallInfo((PublishedFileId_t)iWorkshopId, &iSizeOnDisk, szFolder, sizeof(szFolder), &iTimeStamp) || !szFolder[0])
		return false;

	char szPath[MAX_PATH];
	V_snprintf(szPath, sizeof(szPath), "%s/%llu_dir.vpk", szFolder, iWorkshopId);
	FILE* pFile = fopen(szPath, "rb");
	if (!pFile)
	{
		V_snprintf(szPath, sizeof(szPath), "%s/%llu.vpk", szFolder, iWorkshopId);
		pFile = fopen(szPath, "rb");
	}
	if (!pFile)
		return false;

	uint32 iSignature = 0, iVersion = 0, iTreeSize = 0;
	bool bFound = false;
	if (fread(&iSignature, 1, 4, pFile) == 4 && fread(&iVersion, 1, 4, pFile) == 4 && fread(&iTreeSize, 1, 4, pFile) == 4 &&
		iSignature == 0x55AA1234 && (iVersion == 1 || iVersion == 2))
	{
		fseek(pFile, iVersion == 1 ? 12 : 28, SEEK_SET);

		auto ReadString = [&](std::string& str) {
			str.clear();
			int iChar;
			while ((iChar = fgetc(pFile)) != EOF)
			{
				if (iChar == 0)
					return true;
				str.push_back((char)iChar);
			}
			return false;
		};

		std::string strExt, strDir, strFileName;
		while (ReadString(strExt) && !strExt.empty())
		{
			while (ReadString(strDir) && !strDir.empty())
			{
				while (ReadString(strFileName) && !strFileName.empty())
				{
					uint32 iCRC = 0, iEntryOffset = 0, iEntryLength = 0;
					uint16 iPreloadLength = 0, iArchiveIndex = 0, iTerminator = 0;
					if (fread(&iCRC, 1, 4, pFile) != 4 || fread(&iPreloadLength, 1, 2, pFile) != 2 || fread(&iArchiveIndex, 1, 2, pFile) != 2 ||
						fread(&iEntryOffset, 1, 4, pFile) != 4 || fread(&iEntryLength, 1, 4, pFile) != 4 || fread(&iTerminator, 1, 2, pFile) != 2)
						break;
					if (iPreloadLength)
						fseek(pFile, iPreloadLength, SEEK_CUR);

					if (!V_stricmp(strExt.c_str(), "vpk") && !V_stricmp(strDir.c_str(), "maps"))
					{
						// The addon VPK can hold several maps (main map + skybox/prefab worlds).
						// The engine loads the alphabetically first map entry; match that instead
						// of blindly taking whatever entry the directory tree lists first.
						if (!bFound || V_stricmp(strFileName.c_str(), strOutName.c_str()) < 0)
						{
							strOutName = strFileName;
							bFound = true;
						}
					}
				}
			}
		}
	}

	fclose(pFile);
	return bFound;
}

void CMapVoteSystem::ApplyCollectionMapList(std::vector<std::pair<std::string, uint64>>& vecMaps, bool bReloadMap)
{
	m_vecMapList.clear();

	for (auto& [strName, iWorkshopId] : vecMaps)
	{
		bool bIsEnabled = true;
		std::string strDisplayName;
		std::string strCnName;
		int iMinPlayers = 0;
		int iMaxPlayers = 64;
		float fCooldown = 0.0f;
		std::vector<std::string> vecGroups;
		std::string strTag;

		// The "Maps" section can key an override either by the workshop title the
		// collection query reports or by the engine map name resolved from the VPK.
		auto applyOverride = [&](const ordered_json& jsonEntry) {
			if (jsonEntry.contains("enabled"))
				bIsEnabled = jsonEntry.value("enabled", true);
			if (jsonEntry.contains("display_name"))
				strDisplayName = jsonEntry.value("display_name", "");
			if (jsonEntry.contains("cn_name"))
				strCnName = jsonEntry.value("cn_name", "");
			if (jsonEntry.contains("min_players"))
				iMinPlayers = jsonEntry.value("min_players", 0);
			if (jsonEntry.contains("max_players"))
				iMaxPlayers = jsonEntry.value("max_players", 64);
			if (jsonEntry.contains("cooldown"))
				fCooldown = jsonEntry.value("cooldown", 0.0f);
			if (jsonEntry.contains("tag"))
				strTag = jsonEntry.value("tag", "");

			if (jsonEntry.contains("groups") && jsonEntry["groups"].size() > 0)
			{
				vecGroups.clear();
				for (auto& [key, group] : jsonEntry["groups"].items())
					vecGroups.push_back(group);
			}
		};

		if (g_jsonMapOverrides.contains(strName) && g_jsonMapOverrides[strName].is_object())
			applyOverride(g_jsonMapOverrides[strName]);

		std::string strResolvedName;
		if (!ResolveWorkshopMapName(iWorkshopId, strResolvedName))
		{
			// Never fall back to the workshop title (it can be a decorated Chinese display name):
			// only maps whose real engine map name can be resolved from the addon VPK go into the pool.
			Message("[MapVotes] Skipping workshop item %llu (%s): map name could not be resolved from its VPK\n", iWorkshopId, strName.c_str());
			continue;
		}
		strName = strResolvedName;

		if (g_jsonMapOverrides.contains(strName) && g_jsonMapOverrides[strName].is_object())
			applyOverride(g_jsonMapOverrides[strName]);

		m_vecMapList.push_back(std::make_shared<CMap>(strName, iWorkshopId, false, strDisplayName, bIsEnabled, iMinPlayers, iMaxPlayers,
													  fCooldown, vecGroups, strTag, strCnName));
	}

	m_bCollectionMapListPending = false;

	if (m_vecMapList.empty())
	{
		Message("Workshop collection %llu produced no usable maps\n", m_iWorkshopCollectionId);
		return;
	}

	m_bMapListLoaded = true;
	Message("Loaded %d maps from workshop collection %llu\n", (int)m_vecMapList.size(), m_iWorkshopCollectionId);

	// Same map group rebuild the hand-written list path does.
	if (g_pGameTypes)
		CALL_VIRTUAL(void, g_GameConfig->GetOffset("IGameTypes_CreateWorkshopMapGroup"), g_pGameTypes, "workshop");

	if (bReloadMap && m_bCollectionReloadMap)
	{
		m_bCollectionReloadMap = false;
		if (GetCurrentMap())
			GetCurrentMap()->Load();
	}
}

bool CMapVoteSystem::LoadMapList()
{
	// This is called when the Steam API is init'd, now is the time to register this
	m_CallbackDownloadItemResult.Register(this, &CMapVoteSystem::OnMapDownloaded);

	m_vecMapList.clear();
	m_vecGroups.clear();
	m_vecCooldowns.clear();

	const char* pszMapListPath = "addons/cs2fixes/configs/maplist.jsonc";
	char szPath[MAX_PATH];
	V_snprintf(szPath, sizeof(szPath), "%s%s%s", Plat_GetGameDirectory(), "/csgo/", pszMapListPath);
	std::ifstream mapListFile(szPath);

	if (!mapListFile.is_open())
	{
		Panic("Failed to open %s, map list not loaded!\n", pszMapListPath);
		return false;
	}

	ordered_json jsonMaps = ordered_json::parse(mapListFile, nullptr, false, true);

	if (jsonMaps.is_discarded())
	{
		Panic("Failed parsing JSON from %s, map list not loaded!\n", pszMapListPath);
		return false;
	}

	m_timeMapListModified = std::filesystem::last_write_time(szPath);
	LoadCooldowns();

	// A collection id replaces the hand-written per-map list with the collection's children.
	m_iWorkshopCollectionId = jsonMaps.value("Collection", (uint64)0);
	g_jsonMapOverrides = jsonMaps.value("Maps", ordered_json());

	for (auto& [strSection, jsonSection] : jsonMaps.items())
	{
		if (!jsonSection.is_object())
			continue;
		for (auto& [strEntry, jsonEntry] : jsonSection.items())
		{
			if (strSection == "Groups")
			{
				m_vecGroups.push_back(std::make_shared<CGroup>(strEntry, jsonEntry.value("enabled", true), jsonEntry.value("cooldown", 0.0f)));
			}
			else if (strSection == "Maps" && m_iWorkshopCollectionId == 0)
			{
				// Seems like uint64 needs special handling
				uint64 iWorkshopId = 0;

				if (jsonEntry.contains("workshop_id"))
					iWorkshopId = jsonEntry["workshop_id"].get<uint64>();

				bool bIsEnabled = jsonEntry.value("enabled", true);
				std::string strDisplayName = jsonEntry.value("display_name", "");
				int iMinPlayers = jsonEntry.value("min_players", 0);
				int iMaxPlayers = jsonEntry.value("max_players", 64);
				float fCooldown = jsonEntry.value("cooldown", 0.0f);
				std::vector<std::string> vecGroups;
				std::string strTag = jsonEntry.value("tag", "");
				std::string strCnName = jsonEntry.value("cn_name", "");

				if (jsonEntry.contains("groups") && jsonEntry["groups"].size() > 0)
					for (auto& [key, group] : jsonEntry["groups"].items())
						vecGroups.push_back(group);

				if (iWorkshopId != 0)
					QueueMapDownload(iWorkshopId);

				// We just append the maps to the map list
				m_vecMapList.push_back(std::make_shared<CMap>(strEntry, iWorkshopId, false, strDisplayName, bIsEnabled, iMinPlayers, iMaxPlayers, fCooldown, vecGroups, strTag, strCnName));
			}
		}
	}

	if (m_iWorkshopCollectionId != 0)
	{
		// The query is async; ApplyCollectionMapList finishes building the pool.
		m_bCollectionMapListPending = true;
		CMapCollectionQuery::Start(m_iWorkshopCollectionId);
		return true;
	}

	m_pDownloadProgressTimer = CTimer::Create(0.f, TIMERFLAG_NONE, []() {
		if (g_pMapVoteSystem->GetDownloadQueueSize() == 0)
			return -1.f;

		g_pMapVoteSystem->PrintDownloadProgress();

		return 1.f;
	});

	// Print all the maps
	for (int i = 0; i < GetMapListSize(); i++)
	{
		std::shared_ptr<CMap> map = m_vecMapList[i];
		std::string groups = "";

		for (std::string group : map->GetGroups())
			groups += group + ", ";

		if (groups != "")
			groups.erase(groups.length() - 2);

		if (map->GetWorkshopId() == 0)
			ConMsg("Map %d is %s, which is %s. MinPlayers: %d MaxPlayers: %d Custom Cooldown: %.2f Groups: %s\n", i, map->GetName(), map->IsEnabled() ? "enabled" : "disabled", map->GetMinPlayers(), map->GetMaxPlayers(), map->GetCustomCooldown(), groups.c_str());
		else
			ConMsg("Map %d is %s with workshop id %llu, which is %s. MinPlayers: %d MaxPlayers: %d Custom Cooldown: %.2f Groups: %s\n", i, map->GetName(), map->GetWorkshopId(), map->IsEnabled() ? "enabled" : "disabled", map->GetMinPlayers(), map->GetMaxPlayers(), map->GetCustomCooldown(), groups.c_str());
	}

	m_bMapListLoaded = true;

	return true;
}

bool CMapVoteSystem::LoadCooldowns()
{
	const char* pszCooldownsFilePath = "addons/cs2fixes/data/cooldowns.jsonc";
	char szPath[MAX_PATH];
	V_snprintf(szPath, sizeof(szPath), "%s%s%s", Plat_GetGameDirectory(), "/csgo/", pszCooldownsFilePath);
	std::ifstream cooldownsFile(szPath);

	if (!cooldownsFile.is_open())
	{
		Message("Failed to open %s, resetting all cooldowns to 0\n", pszCooldownsFilePath);
		return false;
	}

	ordered_json jsonCooldownsRoot = ordered_json::parse(cooldownsFile, nullptr, false, true);

	if (jsonCooldownsRoot.is_discarded())
	{
		Message("Failed parsing JSON from %s, resetting all cooldowns to 0\n", pszCooldownsFilePath);
		return false;
	}

	ordered_json jsonCooldowns = jsonCooldownsRoot.value("Cooldowns", ordered_json());

	for (auto& [strMapName, iCooldown] : jsonCooldowns.items())
	{
		time_t timeCooldown = iCooldown;

		if (timeCooldown > std::time(0))
		{
			std::shared_ptr<CCooldown> pCooldown = std::make_shared<CCooldown>(strMapName);

			pCooldown->SetTimeCooldown(timeCooldown);
			m_vecCooldowns.push_back(pCooldown);
		}
	}

	return true;
}

bool CMapVoteSystem::IsIntermissionAllowed(bool bCheckOnly)
{
	// We need to prevent "ending the map twice" as it messes with ongoing map votes
	// This seems to be a CS2 bug that occurs when the round ends while already on the map end screen
	if (m_bIntermissionStarted)
		return false;

	// Should be false in GoToIntermission hook, true if checking anywhere else
	if (!bCheckOnly)
		m_bIntermissionStarted = true;

	return true;
}

void CMapVoteSystem::CreateWorkshopMapGroup(CUtlStringList& mapList)
{
	for (auto pMap : m_vecMapList)
		mapList.CopyAndAddToTail(pMap->GetDisplayName());
}

bool CMapVoteSystem::WriteMapCooldownsToFile()
{
	const char* pszJsonPath = "addons/cs2fixes/data/cooldowns.jsonc";
	char szPath[MAX_PATH];
	V_snprintf(szPath, sizeof(szPath), "%s%s%s", Plat_GetGameDirectory(), "/csgo/", pszJsonPath);
	std::ofstream jsonFile(szPath);
	ordered_json jsonCooldowns;

	if (!jsonFile.is_open())
	{
		Panic("Failed to open %s\n", pszJsonPath);
		return false;
	}

	jsonCooldowns["Cooldowns"] = ordered_json(ordered_json::value_t::object);

	for (std::shared_ptr<CCooldown> pCooldown : m_vecCooldowns)
		if (pCooldown->GetTimeCooldown() > std::time(0))
			jsonCooldowns["Cooldowns"][pCooldown->GetMapName()] = pCooldown->GetTimeCooldown();

	jsonFile << std::setfill('\t') << std::setw(1) << jsonCooldowns << std::endl;
	return true;
}

void CMapVoteSystem::OnPlayerCountChange()
{
	if (!g_cvarVoteManagerEnable.Get() || m_bIsVoteOngoing || !GetGlobals())
		return;

	int iOnlinePlayers = g_playerManager->GetOnlinePlayerCount(false);

	if (iOnlinePlayers > m_iSessionMaxPlayerCount)
		m_iSessionMaxPlayerCount = iOnlinePlayers;

	for (int i = 0; i < GetGlobals()->maxClients; i++)
	{
		int iNominatedMapIndex = m_arrPlayerNominations[i];

		// Ignore unset nominations (negative index)
		if (iNominatedMapIndex < 0)
			continue;

		auto pMap = GetMapByIndex(iNominatedMapIndex);

		// Check if nominated map still meets criteria for nomination
		if (!pMap->IsAvailable())
		{
			ClearPlayerInfo(i);
			CCSPlayerController* pPlayer = CCSPlayerController::FromSlot(i);
			if (!pPlayer)
				continue;

			ClientPrint(pPlayer, HUD_PRINTTALK, CHAT_PREFIX "Your nomination for \x06%s \x01has been removed because the player count requirements are no longer met.", pMap->GetName());
		}
	}
}

void CMapVoteSystem::ApplyGameSettings(const char* pszMapName, uint64 iWorkshopId)
{
	auto pair = GetMapInfoByIdentifiers(pszMapName, iWorkshopId);

	if (pair.first != -1)
		SetCurrentMap(pair.second);
	else
		SetCurrentMap(std::make_shared<CMap>(pszMapName, iWorkshopId, pszMapName[0] == '\0' && iWorkshopId == 0));

	if (!g_cvarVoteManagerEnable.Get())
		return;

	ProcessGroupCooldowns();
}

void CMapVoteSystem::OnLevelShutdown()
{
	bool bApplyCooldowns = m_iSessionMaxPlayerCount > g_cvarVoteBypassCooldownMaxCount.Get();

	if (bApplyCooldowns)
	{
		// Put the map on cooldown as we transition to the next map
		PutMapOnCooldown(GetCurrentMap()->GetName());
	}

	// Fully apply or discard pending group cooldowns
	for (std::shared_ptr<CCooldown> pCooldown : m_vecCooldowns)
	{
		if (pCooldown->GetPendingCooldown() > 0.0f)
		{
			if (bApplyCooldowns)
				PutMapOnCooldown(pCooldown->GetMapName(), pCooldown->GetPendingCooldown());

			pCooldown->SetPendingCooldown(0.0f);
		}
	}

	if (IsMapListLoaded())
	{
		WriteMapCooldownsToFile();

		char szPath[MAX_PATH];
		V_snprintf(szPath, sizeof(szPath), "%s%s", Plat_GetGameDirectory(), "/csgo/addons/cs2fixes/configs/maplist.jsonc");

		// If maplist.jsonc was updated, automatically reload the map list without a map change (map is about to change anyways)
		if (m_timeMapListModified != std::filesystem::last_write_time(szPath))
			ReloadMapList(false);
	}

	m_iSessionMaxPlayerCount = 0;
}

std::string CMapVoteSystem::ConvertFloatToString(float fValue, int precision)
{
	std::stringstream stream;
	stream.precision(precision);
	stream << std::fixed << fValue;
	std::string str = stream.str();

	// Ensure that there is a decimal point somewhere (there should be)
	if (str.find('.') != std::string::npos)
	{
		// Remove trailing zeroes
		str = str.substr(0, str.find_last_not_of('0') + 1);
		// If the decimal point is now the last character, remove that as well
		if (str.find('.') == str.size() - 1)
			str = str.substr(0, str.size() - 1);
	}

	return str;
}

std::string CMapVoteSystem::GetMapCooldownText(const char* pszMapName, bool bPlural)
{
	std::shared_ptr<CCooldown> pCooldown = GetMapCooldown(pszMapName);
	float fValue;
	std::string response;

	if (pCooldown->GetCurrentCooldown() > 23.99f)
	{
		fValue = roundf(pCooldown->GetCurrentCooldown() / 24 * 100) / 100;
		response = ConvertFloatToString(fValue, 2) + " day";
	}
	else if (pCooldown->GetCurrentCooldown() <= 0.995f)
	{
		fValue = roundf(pCooldown->GetCurrentCooldown() * 60);

		// Rounding edge case
		if (fValue == 0.0f)
			fValue = 1.0f;

		response = ConvertFloatToString(fValue, 0) + " minute";
	}
	else
	{
		fValue = roundf(pCooldown->GetCurrentCooldown() * 100) / 100;
		response = ConvertFloatToString(fValue, 2) + " hour";
	}

	if (bPlural && fValue != 1.0f)
		response += "s";

	if (pCooldown->IsPending())
		response += " pending";

	return response;
}

void CMapVoteSystem::PutMapOnCooldown(const char* pszMapName, float fCooldown)
{
	if (g_bDisableCooldowns)
		return;

	auto pMap = GetMapFromString(pszMapName);

	// If custom cooldown wasn't passed, use the normal cooldown for this map
	if (fCooldown == 0.0f)
	{
		if (pMap && pMap->GetCustomCooldown() != 0.0f)
			fCooldown = pMap->GetCustomCooldown();
		else
			fCooldown = g_cvarVoteMapsCooldown.Get();

		// Add randomness if applicable
		if (g_cvarVoteMapsCooldown.Get() != 0.0f)
		{
			float flRandomValue = ((float)rand() / (float)RAND_MAX) * g_cvarVoteMapsCooldownRng.Get();

			if (rand() % 2)
				fCooldown += flRandomValue;
			else
				fCooldown -= flRandomValue;
		}
	}

	time_t timeCooldown = std::time(0) + (time_t)(fCooldown * 60 * 60);
	std::shared_ptr<CCooldown> pCooldown = GetMapCooldown(pszMapName);

	// Ensure we don't overwrite a longer cooldown
	if (pCooldown->GetTimeCooldown() < timeCooldown)
		pCooldown->SetTimeCooldown(timeCooldown);
}

void CMapVoteSystem::ProcessGroupCooldowns()
{
	std::vector<std::string> vecCurrentMapGroups = GetCurrentMap()->GetGroups();

	for (std::string groupName : vecCurrentMapGroups)
	{
		std::shared_ptr<CGroup> pGroup = GetGroupFromString(groupName.c_str());

		if (!pGroup)
		{
			Panic("Invalid group name %s defined for map %s\n", groupName.c_str(), GetCurrentMap()->GetName());
			continue;
		}

		if (!pGroup->IsEnabled())
			continue;

		// Check entire map list for other maps in this group, and give them the group cooldown (pending)
		for (auto pMap : m_vecMapList)
		{
			if (*GetCurrentMap() != *pMap && pMap->IsEnabled() && pMap->HasGroup(groupName))
			{
				float fCooldown = pGroup->GetCooldown() == 0.0f ? g_cvarVoteMapsCooldown.Get() : pGroup->GetCooldown();
				std::shared_ptr<CCooldown> pCooldown = pMap->GetCooldown();

				// Ensure we don't overwrite a longer cooldown
				if (pCooldown->GetPendingCooldown() < fCooldown)
					pCooldown->SetPendingCooldown(fCooldown);
			}
		}
	}
}

std::shared_ptr<CCooldown> CMapVoteSystem::GetMapCooldown(const char* pszMapName)
{
	for (std::shared_ptr<CCooldown> pCooldown : m_vecCooldowns)
		if (!V_strcasecmp(pszMapName, pCooldown->GetMapName()))
			return pCooldown;

	// Never been on cooldown, create new object
	std::shared_ptr<CCooldown> pCooldown = std::make_shared<CCooldown>(pszMapName);
	m_vecCooldowns.push_back(pCooldown);

	return pCooldown;
}

bool CCooldown::IsOnCooldown()
{
	return GetCurrentCooldown() > 0.0f && g_playerManager->GetOnlinePlayerCount(false) > g_cvarVoteBypassCooldownMaxCount.Get();
}

float CCooldown::GetCurrentCooldown()
{
	time_t timeCurrent = std::time(0);

	// Use pending cooldown first if present
	float fRemainingTime = GetPendingCooldown();

	// Calculate decimal hours
	float fCurrentRemainingTime = (GetTimeCooldown() - timeCurrent) / 60.0f / 60.0f;

	// Check if current cooldown should override
	if (GetTimeCooldown() > timeCurrent && fCurrentRemainingTime > fRemainingTime)
		fRemainingTime = fCurrentRemainingTime;

	return fRemainingTime;
}

bool CMapVoteSystem::ReloadMapList(bool bReloadMap)
{
	if (g_pMapVoteSystem->GetDownloadQueueSize() != 0)
	{
		m_DownloadQueue.clear();

		if (!m_pDownloadProgressTimer.expired())
			m_pDownloadProgressTimer.lock()->Cancel();

		if (!m_pDownloadTimer.expired())
			m_pDownloadTimer.lock()->Cancel();
	}

	if (!g_pMapVoteSystem->LoadMapList())
		return false;

	if (m_bCollectionMapListPending)
	{
		// The collection query is async; ApplyCollectionMapList rebuilds the map group
		// and reloads the map when it completes.
		m_bCollectionReloadMap = bReloadMap;
		return true;
	}

	// A CUtlStringList param is also expected, but we build it in our CreateWorkshopMapGroup pre-hook anyways
	CALL_VIRTUAL(void, g_GameConfig->GetOffset("IGameTypes_CreateWorkshopMapGroup"), g_pGameTypes, "workshop");

	// Updating the mapgroup requires reloading the map for everything to load properly
	if (bReloadMap)
		return GetCurrentMap()->Load();

	return true;
}

std::pair<int, std::shared_ptr<CMap>> CMapVoteSystem::GetMapInfoByIdentifiers(const char* pszMapName, uint64 iWorkshopId)
{
	for (int i = 0; i < GetMapListSize(); i++)
	{
		auto pMap = GetMapByIndex(i);

		if ((pMap->GetName()[0] != '\0' && !V_strcasecmp(pMap->GetName(), pszMapName)) || (pMap->GetWorkshopId() != 0 && pMap->GetWorkshopId() == iWorkshopId))
			return {i, pMap};
	}

	return {-1, nullptr};
}

std::shared_ptr<CMapSystemWorkshopDetailsQuery> CMapSystemWorkshopDetailsQuery::Create(uint64 iWorkshopId, CCSPlayerController* pController, QueryCallback_t callbackSuccess)
{
	if (!GetSteamUGC())
	{
		ReportCreateFailure(iWorkshopId, pController, callbackSuccess);
		return nullptr;
	}

	uint64 iWorkshopIDArray[1] = {iWorkshopId};
	UGCQueryHandle_t hQuery = GetSteamUGC()->CreateQueryUGCDetailsRequest(iWorkshopIDArray, 1);

	if (hQuery == k_UGCQueryHandleInvalid)
	{
		ReportCreateFailure(iWorkshopId, pController, callbackSuccess);
		return nullptr;
	}

	GetSteamUGC()->SetAllowCachedResponse(hQuery, 0);
	SteamAPICall_t hCall = GetSteamUGC()->SendQueryUGCRequest(hQuery);

	if (hCall == k_uAPICallInvalid)
	{
		GetSteamUGC()->ReleaseQueryUGCRequest(hQuery);
		ReportCreateFailure(iWorkshopId, pController, callbackSuccess);
		return nullptr;
	}

	auto pQuery = std::make_shared<CMapSystemWorkshopDetailsQuery>(hQuery, iWorkshopId, pController, callbackSuccess);
	g_pMapVoteSystem->AddWorkshopDetailsQuery(pQuery);
	pQuery->m_CallResult.Set(hCall, pQuery.get(), &CMapSystemWorkshopDetailsQuery::OnQueryCompleted);

	return pQuery;
}

void CMapSystemWorkshopDetailsQuery::ReportCreateFailure(uint64 iWorkshopId, CCSPlayerController* pController, QueryCallback_t callbackSuccess)
{
	Message("Failed to query workshop map information for ID %llu\n", iWorkshopId);

	if (callbackSuccess)
		ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Failed to query workshop map information for ID \x06%llu\x01.", iWorkshopId);
}

void CMapSystemWorkshopDetailsQuery::OnQueryCompleted(SteamUGCQueryCompleted_t* pCompletedQuery, bool bFailed)
{
	CCSPlayerController* pController = m_hController.Get();
	SteamUGCDetails_t details;

	// Is this a player map lookup? Only allow null controller if controller was originally null (console)
	bool bMapLookupActive = m_callbackSuccess && (m_bConsole || pController);

	if (bFailed || pCompletedQuery->m_eResult != k_EResultOK || pCompletedQuery->m_unNumResultsReturned < 1 || !GetSteamUGC()->GetQueryUGCResult(pCompletedQuery->m_handle, 0, &details) || details.m_eResult != k_EResultOK)
	{
		if (bMapLookupActive)
			ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "Failed to query workshop map information for ID \x06%llu\x01.", m_iWorkshopId);
		else
			Message("Failed to query workshop map information for ID %llu\n", m_iWorkshopId);
	}
	else if (details.m_nConsumerAppID != 730 || details.m_eFileType != k_EWorkshopFileTypeCommunity)
	{
		if (bMapLookupActive)
			ClientPrint(pController, HUD_PRINTTALK, CHAT_PREFIX "The ID \x06%llu\x01 is not a valid CS2 workshop map.", m_iWorkshopId);
	}
	else
	{
		// Map migrations also need to know when maps were updated
		g_pMapMigrations->UpdateMapUpdateTime(m_iWorkshopId, details.m_rtimeUpdated);

		if (bMapLookupActive)
		{
			// Try to get a head start on downloading the map if needed
			GetSteamUGC()->DownloadItem(m_iWorkshopId, false);
			m_callbackSuccess(std::make_shared<CMap>(details.m_rgchTitle, m_iWorkshopId), pController);
		}
	}

	if (GetSteamUGC())
		GetSteamUGC()->ReleaseQueryUGCRequest(m_hQuery);

	g_pMapVoteSystem->RemoveWorkshopDetailsQuery(shared_from_this());
}
