# TBC compatibility notes

These guides describe behavior measured against client 2.4.3 (build 8606). Each guide identifies relevant game data, implementation details and limits of its comparisons. Evidence paths beginning with `_experiments/` refer to captures in the separate CMaNGOS comparison workspace. Tests shipped with WoWee live in `tests/`.

## FrameXML and addons

- [TBC interface compatibility](tbc-interface.md)
- [TBC widget layout and text](tbc-widget-layout.md)
- [TBC Lua and addon loading](tbc-addon-loading.md)
- [The widget system](widget-system.md)
- [Chat continuation lines](chat-indentation.md)
- [TBC overhead labels and hover](tbc-overhead-labels.md)
- [World object tooltips](world-object-tooltips.md)
- [Mirror timer stacking](mirror-timer-stacking.md)

## Items, groups and combat

- [TBC inventory and social interface](tbc-inventory-social.md)
- [TBC class spells and action bars](tbc-class-spells.md)
- [TBC targeting and combat feedback](tbc-combat-feedback.md)
- [Game-object interaction](game-object-interaction.md)
- [Readable game object animation](readable-game-object-animation.md)
- [Equipment proficiencies](equipment-proficiencies.md)
- [Profession trainer groups](trainer-categories.md)
- [Gathering animation and loot](gathering-loot.md)
- [Corpse gathering presentation](corpse-gathering.md)
- [Party identity and map positions](party-state.md)
- [Party stats and map input](party-stats-and-map-input.md)
- [TBC Looking For Group / Looking For More](tbc-lfg.md)
- [PvP preference](pvp-menu.md)
- [Target commands](target-by-name.md)
- [TBC resource tracking](resource-tracking.md)
- [Non-combat companion presentation](companion-pets.md)
- [Ghost presentation](ghost-presentation.md)

## Movement and animation

- [TBC movement and collision](tbc-movement.md)
- [Floor contact](floor-contact.md)
- [Collision replay data](collision-replay.md)
- [Aquatic creature placement](aquatic-creature-placement.md)
- [Swimming jumps](swimming-jumps.md)
- [Teleport movement and entity visibility](teleport-movement.md)
- [TBC moving transport timing](transport-timing.md)
- [TBC flight-point discovery](tbc-flight-discovery.md)
- [TBC speed and level difficulty](tbc-speed-and-difficulty.md)
- [TBC unit animation and rendering](tbc-unit-animation.md)
- [Legacy animation time](legacy-animation-time.md)
- [Unit size: selection circle and cursor picking (build 8606)](unit-size-rules.md)
- [Gesture weapon presentation](gesture-weapon-presentation.md)
- [Emote stances](emote_stances.md)
- [NPC lower-body equipment meshes](npc-equipment-geosets.md)
- [Mounted NPCs and detection markers](mounted-npc-and-detection-markers.md)

## Maps and terrain

- [Current map zone](current-map-zone.md)
- [Zone announcements](zone-announcements.md)
- [Interior minimaps](interior-minimap.md)
- [TBC minimap markers](minimap-markers.md)
- [Terrain liquid coverage](terrain-liquid-masks.md)
- [Liquid volume queries](liquid-volumes.md)
- [Authored water lighting](water-lighting.md)
- [Legacy WMO water](legacy-indoor-water.md)
- [Foliage face culling](foliage-culling.md)

## Lighting, models and effects

- [Sky System & Azeroth Astronomy](SKY_SYSTEM.md)
- [TBC weather rendering](tbc-weather.md)
- [WMO lighting and face orientation](wmo-lighting.md)
- [Authored WMO fog](wmo-fog.md)
- [M2 texture stages](m2-material-stages.md)
- [Authored M2 particle motion](authored-particles.md)
- [TBC spell visual kits](tbc-spell-visuals.md)
- [TBC spell beams and chains](tbc-spell-beams.md)
- [Persistent spell models](persistent-spell-models.md)
- [Meeting stone summoning effects](meeting-stone-effects.md)

## Measurement and reproduction

- [External comparison camera](view-sync.md)
- [Session record and replay](session-replay.md)
- [Ticks that do not draw](draw-schedule.md)
- [Performance, Settings, and Multi-Client Scaling](performance.md)
- [Incremental build cache](incremental-builds.md)
