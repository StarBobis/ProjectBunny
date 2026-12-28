// CPU only. Load actual INI sections so a missing snapshot finalization cannot
// accidentally pass by testing a hand-built bucket.
void TestIndexedSelector()
{
	const auto dir = CreateAuditFixtureDirectory(L"indexed-selector-", "create selector fixture");
	const auto ini = dir / L"main.ini";
	constexpr uint32_t hash = 0x12345678;
	unsigned sections = 0;
	{
		std::ofstream out(ini);
		auto add = [&](uint32_t first, const std::string &selector) {
			out << "[TextureOverrideSelector" << ++sections << "]\nhash=12345678\n"
				"match_indexed_draw=1\nmatch_index_count=3\nmatch_first_index=" << first <<
				"\nhandling=skip\n" << selector << '\n';
		};
		add(1, "match_instance_count=1");
		add(2, "match_first_instance=7\nmatch_vertex_count=0\nmatch_first_vertex=4");
		for (unsigned i = 0; i < 64; ++i)
			add(3, "match_instance_count=2\nmatch_first_instance=" + std::to_string(i));
		for (unsigned i : {9u, 7u, 10u, 8u})
			add(4, "match_first_instance=" + std::to_string(i));
		add(5, "match_first_instance=4294967295");
		add(5, "match_first_instance=4294967294");

		// Overlap, equal-priority ties, sparse keys and runtime predicates.
		add(6, "match_first_instance=7");
		add(6, "match_first_instance=7");
		add(6, "match_first_instance=9");
		add(7, "match_priority=1");
		add(7, "match_first_instance=7\nmatch_priority=2");
		add(8, "match_first_instance=0");
		add(8, "match_first_instance=4294967295");
		add(9, "match_first_instance=>=7");
		add(10, "match_first_instance=7\nmatch_instance_count=>1");
		add(11, "match_first_instance=7\nmatch_vb1_hash=abcdef01");
		add(12, "match_first_instance=7\ncs_hash=1111222233334444");
		add(13, "match_first_instance=7\nmatch_preskin_output=ResourceOutput");
		add(14, "match_first_instance=7\nmatch_first_vertex=res_width");
		Require(out.good(), "write selector fixture");
	}
	Require(DX12ModRuntimeLoad(ini.c_str()), "load independent indexed selectors");
	const auto snapshot = CommandExecutionRuntimeSnapshotTlsRef();
	Require(snapshot && snapshot->independentIndexedOverrides.size() == 14 &&
		gTextureOverrides.at(hash).size() == sections, "compile all indexed selector sections");

	DX12SetTextureMatchResolution(4, 3);
	DrawCallParameters call;
	call.IndexCount = 3;
	auto check = [&](uint32_t first, bool active) {
		call.FirstIndex = first;
		const auto &bucket = snapshot->independentIndexedOverrides.at(snapshot->IndexedRangeKey(first, 3)).at(hash);
		// Supply alternating VB1 and PreSkin state without creating a device.
		auto matches = [&](const Bunny::TextureOverrideConfig &cfg) {
			return DX12ModTextureOverrideMatchesPreSkinIdentity(cfg, active ? cfg.matchPreSkinOutputTag : 0) &&
				(!cfg.hasMatchVb1Hash || (active && cfg.matchVb1Hash == 0xabcdef01)) &&
				TextureOverrideMatchesDrawContext(cfg, 0, call.IndexCount, call.InstanceCount,
					call.FirstVertex, first, call.FirstInstance) &&
				(!TextureOverrideDependsOnActivePreSkin(cfg) || active);
		};
		const Bunny::TextureOverrideConfig *expected = nullptr;
		for (const auto &cfg : gTextureOverrides.at(hash)) {
			if (cfg.matchFirstIndex.value == first && (!expected || cfg.matchPriority > expected->matchPriority) &&
				matches(cfg))
				expected = &cfg;
		}
		unsigned scans = 0;
		const auto *selected = bucket.Select(call, [&](const auto &candidate) {
			++scans;
			return matches(*candidate.config);
		});
		Require((scans == 0) == (first <= 5), "only proven static buckets bypass the predicate scan");
		Require(expected ? selected && selected->config->section == expected->section &&
			snapshot->textureOverridesBySectionId.at(selected->sectionId).get() == selected->config : !selected,
			"indexed lookup agrees with the original ordered priority scan");
	};
	for (uint32_t first = 1; first <= 14; ++first)
		for (uint32_t count : {0u, 1u, 2u})
			for (uint32_t vertex : {0u, 4u}) {
				call.InstanceCount = count;
				call.FirstVertex = vertex;
				for (uint32_t i = 0; i < 68; ++i) {
					call.FirstInstance = i < 65 ? i : UINT32_MAX - (i - 65);
					check(first, false);
					check(first, true);
				}
			}

	// Keep the previous generation alive while replacing a dense range with a predicate.
	std::ofstream(ini) << "[TextureOverrideReloaded]\nhash=12345678\nmatch_indexed_draw=1\n"
		"match_first_index=4\nmatch_index_count=3\nmatch_first_instance=>10\nhandling=skip\n";
	Require(DX12ModRuntimeLoad(ini.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"reload indexed selectors");
	const auto reloaded = CommandExecutionRuntimeSnapshotTlsRef();
	Require(reloaded && reloaded != snapshot && reloaded->independentIndexedOverrides.size() == 1,
		"reload replaces old selector tables");
	const auto key = snapshot->IndexedRangeKey(4, 3);
	call.FirstIndex = 4;
	call.FirstInstance = 7;
	const auto &replacement = reloaded->independentIndexedOverrides.at(key).at(hash);
	auto predicate = [&](const auto &candidate) {
		return TextureOverrideMatchesDrawContext(*candidate.config, 0, 3, call.InstanceCount,
			call.FirstVertex, call.FirstIndex, call.FirstInstance);
	};
	Require(snapshot->independentIndexedOverrides.at(key).at(hash).Select(call, predicate) &&
		!replacement.Select(call, predicate),
		"an in-flight snapshot keeps its selector without leaking it into the new generation");
	call.FirstInstance = 11;
	Require(replacement.Select(call, predicate), "the new predicate matches outside the former dense range");
	std::filesystem::remove_all(dir);
}
