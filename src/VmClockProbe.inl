// TEMP PM-CLOCK-01. Only called from the existing SKSE poll task.
// Enqueue a ticket alongside the ordinary clock event. Evidence matching can
// hold it for several polls; compare against meter time at that exact event.
struct VmClockAudit {
    struct Pending { std::uint64_t ticket{}; VmClockProbe::Sample sample; };
    std::array<Pending,32> pending{};
    VmClockProbe probe;
    std::uint64_t ticket{};
    bool enabled{}, warned{}, sawLoading{};

    void Configure(REL::Version version)
    {
        enabled=version==REL::Version{1,5,97,0} || version==REL::Version{1,6,1170,0} ||
                version==REL::Version{1,7,104,0};
        SKSE::log::info("[vm-clock] enabled={} source=FieldProbe regular={} edges={} flags=1:paused,2:menu,4:console,8:journal,16:after_loading,32:freeze,64:timer_pause,128:ui_pause",
            enabled,VmClockProbe::regularLimit,VmClockProbe::edgeLimit);
    }

    std::uint64_t Read(Time stamp, RE::UI* ui, CombatPause pause)
    {
        if (!enabled || !ui) return 0;
        if (pause.loading) { sawLoading=true; return 0; }
        auto* vm=RE::SkyrimVM::GetSingleton();
        const auto* timer=RE::BSTimer::GetSingleton();
        if (!vm || !timer) return 0;
        const auto& data=vm->GetVMRuntimeData();
        // Only read the aligned counters on the game thread. Don't acquire
        // the VM's spinlock while the meter lock is held or retain the VM.
        const volatile auto* counters=&data;
        const auto start=reinterpret_cast<std::uintptr_t>(&counters->currentVMTime);
        const auto end=reinterpret_cast<std::uintptr_t>(&counters->currentVMGameTime)+sizeof(std::uint32_t);
        MEMORY_BASIC_INFORMATION page{};
        if (start%4 || !VirtualQuery(reinterpret_cast<const void*>(start), &page, sizeof(page)) ||
            page.State!=MEM_COMMIT || (page.Protect & (PAGE_GUARD|PAGE_NOACCESS)) ||
            end>reinterpret_cast<std::uintptr_t>(page.BaseAddress)+page.RegionSize) {
            enabled=false;
            SKSE::log::warn("[vm-clock] disabled reason=unreadable_counters");
            return 0;
        }
        VmClockProbe::Sample s{};
        s.wall=stamp;
        s.base=counters->currentVMTime;
        s.game=counters->currentVMGameTime;
        s.menu=counters->currentVMMenuModeTime;
        if (s.base!=counters->currentVMTime || s.game!=counters->currentVMGameTime ||
            s.menu!=counters->currentVMMenuModeTime) return 0;
        s.run=timer->runTimeMS;
        s.smooth=timer->smoothedRunTimeMS;
        s.smoothingSamples=timer->smoothingSampleCount;
        s.pauseCount=pause.timerCount;
        s.multiplier=RE::BSTimer::QGlobalTimeMultiplier();
        if (!std::isfinite(s.multiplier)) return 0;
        s.flags=(pause.Active() ? 1u : 0u) |
            (ui->IsApplicationMenuOpen() || ui->IsItemMenuOpen() || ui->IsModalMenuOpen() ? 2u : 0u) |
            (ui->IsMenuOpen("Console") ? 4u : 0u) | (ui->IsMenuOpen("Journal Menu") ? 8u : 0u) |
            (std::exchange(sawLoading,false) ? 16u : 0u) |
            (pause.frozen ? 32u : 0u) | (pause.timerCount ? 64u : 0u) | (pause.ui ? 128u : 0u);
        ++ticket;
        pending[ticket%pending.size()]={ticket,s};
        return ticket;
    }

    void Emit(std::uint64_t token, const Meter& live)
    {
        if (!token || !enabled) return;
        const auto& slot=pending[token%pending.size()];
        if (slot.ticket!=token) {
            probe.Reset();
            if (!warned) SKSE::log::warn("[vm-clock] stale sample discarded");
            warned=true;
            return;
        }
        auto s=slot.sample;
        s.meter=live.ProbeTimeline();
        s.fight=live.Current()?live.Current()->id:0;
        const auto row=probe.Observe(s);
        if (!row) return;
        SKSE::log::info("[vm-clock] reason={} fight={} flags={} mult={:.3f} wall={} meter={} base={} game={} menu={} run={} "
            "poll_ms={} d_wall={} d_meter={} d_base={} d_game={} d_menu={} d_run={} "
            "smooth={} d_smooth={} smooth_samples={} pause_count={}",
            row->reason,s.fight,s.flags,s.multiplier,s.wall,s.meter,s.base,s.game,s.menu,s.run,
            row->poll,row->wall,row->meter,row->base,row->game,row->menu,row->run,
            s.smooth,row->smooth,s.smoothingSamples,s.pauseCount);
        if (probe.Full()) {
            enabled=false;
            SKSE::log::info("[vm-clock] sample limit reached");
        }
    }
} vmClockAudit;
