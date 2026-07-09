#pragma once
#include "weaponmagazined.h"
#include "rocketlauncher.h"


class CWeaponFakeGrenade;


class CWeaponMagazinedWGrenade : public CWeaponMagazined,
                                 public CRocketLauncher
{
	typedef CWeaponMagazined inherited;
public:
	CWeaponMagazinedWGrenade(ESoundTypes eSoundType = SOUND_TYPE_WEAPON_SUBMACHINEGUN);
	virtual ~CWeaponMagazinedWGrenade();

	virtual void Load(LPCSTR section);
	void LoadLauncherKoeffs();
	virtual BOOL net_Spawn(CSE_Abstract* DC);
	virtual void net_Destroy();
	virtual void net_Export(NET_Packet& P);
	virtual void net_Import(NET_Packet& P);

	virtual void OnH_B_Independent(bool just_before_destroy);

	virtual void save(NET_Packet& output_packet);
	virtual void load(IReader& input_packet);


	virtual bool Attach(PIItem pIItem, bool b_send_event);
	virtual bool Detach(LPCSTR item_section_name, bool b_spawn_item);
	virtual bool CanAttach(PIItem pIItem);
	virtual bool CanDetach(LPCSTR item_section_name);
	virtual void InitAddons();
	virtual bool UseScopeTexture();
	virtual float CurrentZoomFactor();
	virtual u8 GetCurrentHudOffsetIdx();
	virtual void FireEnd();
	void LaunchGrenade();

	virtual void OnStateSwitch(u32 S, u32 oldState);

	virtual void switch2_Reload();
	virtual void switch2_StartAim();
	virtual void switch2_EndAim();


	virtual void state_Fire(float dt);
	virtual void OnShot();
	virtual void OnEvent(NET_Packet& P, u16 type);
	virtual void ReloadMagazine();
	virtual void RefillMagazineForMirror();

	virtual bool Action(u16 cmd, u32 flags);

	//переключение в режим подствольника
	virtual bool SwitchMode(bool force = false);
	void PerformSwitchGL();
	void OnAnimationEnd(u32 state);
	virtual void OnMagazineEmpty();
	virtual bool GetBriefInfo(II_BriefInfo& info);

	virtual bool IsNecessaryItem(const shared_str& item_sect);
	virtual float Weight() const;
	//виртуальные функции для проигрывания анимации HUD
	virtual void PlayAnimShow();
	virtual void PlayAnimHide();
	virtual void PlayAnimReload();
	virtual void PlayAnimIdle();
	virtual void PlayAnimShoot();
	virtual void PlayAnimModeSwitch();
	virtual void PlayAnimFireModeSwitch();
	virtual bool TryPlayAnimBore();

	//Script exports
	void SetAmmoElapsed2(int ammo_count);
	void AmmoTypeForEach2(const ::luabind::functor<bool>& funct);
	virtual void SetAmmoType2(u8 type) { m_ammoType2 = type; };
	u8 GetAmmoType2() { return m_ammoType2; };
	int GetAmmoCount2(u8 ammo2_type) const;

	IC int GetAmmoElapsed2() const
	{
		return iAmmoElapsed2;
	}

	IC int GetAmmoMagSize2() const
	{
		return iMagazineSize2;
	}

	IC bool GetGrenadeLauncherMode() const
	{
		return m_bGrenadeMode;
	}

	IC void SetGrenadeLauncherMode(bool mode)
	{
		if (!IsGrenadeLauncherAttached())
			return;

		if (mode != m_bGrenadeMode)
			PerformSwitchGL();
	}

	// xrRazom: the positional GL-toggle sound SwitchMode() plays. The peer-avatar
	// receive path (apply_equipped) flips the mode via SetGrenadeLauncherMode/
	// PerformSwitchGL directly — SwitchMode's force=false idle-gate would silently
	// drop the switch on a busy avatar weapon, and PLAYER_EQUIPPED is edge-only
	// (no retry). This restores just the audible feedback the observer was missing;
	// PlayAnimModeSwitch/UpdateGrenadeVisibility are HUD-only (no-op off-HUD).
	void xrr_play_gl_switch_sound() { PlaySound("sndSwitch", get_LastFP()); }

	// xrRazom: mode-independent read of the two magazines. PerformSwitchGL swaps
	// the primary and GL magazines (m_magazine <-> m_magazine2, m_ammoType <->
	// m_ammoType2) but does NOT keep iAmmoElapsed2 in sync across the swap — so
	// the only reliable count is the cartridge-vector size of whichever magazine
	// currently holds the grenades. Returns the TRUE primary mag + TRUE underbarrel
	// GL state regardless of m_bGrenadeMode. GL count is <= 63 (engine grenade_count_t).
	void GetCanonicalMagazines(u16& primary_count, u8& primary_type,
	                           u8& gl_count, u8& gl_type)
	{
		if (m_bGrenadeMode)
		{
			// GL is the active magazine after the swap; primary swapped into "2".
			gl_count      = static_cast<u8>(GetAmmoElapsed());
			gl_type       = GetAmmoType();
			primary_count = static_cast<u16>(m_magazine2.size());
			primary_type  = GetAmmoType2();
		}
		else
		{
			primary_count = static_cast<u16>(GetAmmoElapsed());
			primary_type  = GetAmmoType();
			gl_count      = static_cast<u8>(m_magazine2.size());
			gl_type       = GetAmmoType2();
		}
	}

#ifdef CROCKETLAUNCHER_CHANGE
	virtual void UnloadRocket();
#endif

private:
	virtual void net_Spawn_install_upgrades(Upgrades_type saved_upgrades);
	virtual bool install_upgrade_impl(LPCSTR section, bool test);
	virtual bool install_upgrade_ammo_class(LPCSTR section, bool test);

public:
	//дополнительные параметры патронов 
	//для подствольника
	//-	CWeaponAmmo*			m_pAmmo2;
	xr_vector<shared_str> m_ammoTypes2;
	u8 m_ammoType2;

	int iMagazineSize2;
	xr_vector<CCartridge> m_magazine2;

	bool m_bGrenadeMode;

	CCartridge m_DefaultCartridge2;
	u8 iAmmoElapsed2;

	virtual void UpdateGrenadeVisibility(bool visibility);

protected:
	void ApplyLauncherKoeffs();
	void ResetLauncherKoeffs();
};
