  // Draws of index ranges (KYTY_GPU_DRAW_RANGES): a model of many pieces drawn piece by piece and as
  // ranges of one draw gives the same colour, motion and depth, also with a piece left out and with
  // ranges the index buffer does not hold. Then the price of a range on the CP thread.
  void CheckDrawRanges(bool price) {
    constexpr const char *name = "DrawRanges";
    constexpr uintptr_t base = 0x000000020d000000ull;
    constexpr uint64_t allocation_size = 0x100000;
    constexpr uint64_t allocation_alignment = 0x10000;
    constexpr uint64_t vertex_offset = 0x1000;
    constexpr uint64_t pixel_offset = 0x2000;
    constexpr uint64_t metadata_offset = 0x3000;
    constexpr uint64_t tables_offset = 0x10000;
    constexpr uint64_t table_size = 0x80;
    constexpr uint64_t places_offset = 0xc000;
    constexpr uint64_t constants_offset = 0x5000;
    constexpr uint64_t indices_offset = 0x6000;
    constexpr uint64_t data_offset = 0x8000;
    constexpr uint64_t color_offset = 0x20000;
    constexpr uint64_t motion_offset = 0x30000;
    constexpr uint64_t depth_offset = 0x40000;
    constexpr uint64_t htile_offset = 0x60000;
    constexpr u32 extent = 64;
    constexpr u32 pieces = 50;
    constexpr u32 piece_indices = 6;

    // Position xy and a value that is the depth and the colour, from two V#s of one vertex buffer, and what
    // the instance adds to x.
    std::vector<u32> vertex_code;
    vertex_code.push_back(EncodeSMovB32(0, InlineU32(0)));
    vertex_code.push_back(EncodeSmem0(0x02u, 20, 4)); // s_load_dwordx4 s[20:23], s[8:9], 0
    vertex_code.push_back(EncodeSmem1(0));
    vertex_code.push_back(EncodeSmem0(0x02u, 24, 4)); // s_load_dwordx4 s[24:27], s[8:9], 16
    vertex_code.push_back(EncodeSmem1(16));
    vertex_code.push_back(EncodeSmem0(0x02u, 28, 4)); // s_load_dwordx4 s[28:31], s[8:9], 64
    vertex_code.push_back(EncodeSmem1(64));
    vertex_code.push_back(EncodeSopp(0x0c, 0));
    vertex_code.push_back(EncodeVop2(0x01u, 0, Vgpr(8), 5)); // v_cndmask_b32 v0, v8, v5
    vertex_code.push_back(EncodeMubuf0(0x01u, 0, true, false)); // buffer_load_format_xy v[10:11]
    vertex_code.push_back(EncodeMubuf1(10, 5, 0));
    vertex_code.push_back(EncodeMubuf0(0x00u, 0, true, false)); // buffer_load_format_x v12
    vertex_code.push_back(EncodeMubuf1(12, 6, 0));
    vertex_code.push_back(EncodeMubuf0(0x00u, 0, true, false)); // buffer_load_format_x v13, by v8
    vertex_code.push_back(EncodeMubuf1(13, 7, 8));
    vertex_code.push_back(EncodeSopp(0x0c, 0));
    vertex_code.push_back(EncodeVop2(0x03u, 10, Vgpr(10), 13)); // v_add_f32
    AppendVMovLiteral(&vertex_code, 14, 0x3f800000u);
    vertex_code.push_back(EncodeExp0(0x0c, 0xf));
    vertex_code.push_back(EncodeExp1(10, 11, 12, 14));
    vertex_code.push_back(EncodeExp0(0x20, 0xf));
    vertex_code.push_back(EncodeExp1(12, 12, 12, 14));
    AppendEnd(&vertex_code);
    // Colour: the value and a constant. Motion: the same the other way round.
    std::vector<u32> pixel_code;
    pixel_code.push_back(EncodeVintrp(0, 20, 0, 0, 0));
    pixel_code.push_back(EncodeVintrp(1, 20, 0, 0, 1));
    for (u32 c = 0; c < 2; c++) {
      pixel_code.push_back(EncodeMubuf0(0x0cu, 0, false, false)); // buffer_load_dword
      pixel_code.push_back(EncodeMubuf1(21 + c, c, 0));
    }
    pixel_code.push_back(EncodeSopp(0x0c, 0));
    pixel_code.push_back(EncodeVop2(0x03u, 21, Vgpr(21), 22)); // v_add_f32
    pixel_code.push_back(EncodeExp0(0x00, 0xf, false));
    pixel_code.push_back(EncodeExp1(20, 20, 20, 21));
    pixel_code.push_back(EncodeExp0(0x01, 0xf));
    pixel_code.push_back(EncodeExp1(21, 21, 21, 20));
    AppendEnd(&pixel_code);

    EnsureRuntimeContext();
    const PushDescriptorsScope push_descriptors(m_runtime_context, MaxPushDescriptors());
    int64_t direct_offset = -1;
    Require(name, "direct allocation",
            Libs::LibKernel::Memory::KernelAllocateDirectMemory(
                0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), allocation_size,
                allocation_alignment, 0, &direct_offset) == 0,
            "the allocation failed");
    void *mapped = reinterpret_cast<void *>(base);
    Require(name, "direct mapping",
            Libs::LibKernel::Memory::KernelMapDirectMemory(&mapped, allocation_size, 0x3, 0x10,
                                                           direct_offset,
                                                           allocation_alignment) == 0 &&
                mapped == reinterpret_cast<void *>(base),
            "the mapping failed");
    auto *memory = static_cast<uint8_t *>(mapped);
    std::memset(memory, 0, allocation_size);
    const auto vertex_address = base + vertex_offset;
    const auto pixel_address = base + pixel_offset;
    std::memcpy(memory + vertex_offset, vertex_code.data(), vertex_code.size() * sizeof(u32));
    std::memcpy(memory + pixel_offset, pixel_code.data(), pixel_code.size() * sizeof(u32));

    auto *user_data = reinterpret_cast<ShaderUserData *>(memory + metadata_offset);
    auto *direct = reinterpret_cast<uint16_t *>(memory + metadata_offset + 0x100);
    constexpr auto direct_count = static_cast<uint32_t>(AgcDirectResourceType::Last) + 1u;
    std::fill_n(direct, direct_count, AGC_ILLEGAL_DIRECT_OFFSET);
    direct[static_cast<size_t>(AgcDirectResourceType::PtrVertexBufferTable)] = 0;
    direct[static_cast<size_t>(AgcDirectResourceType::PtrVertexAttribDescTable)] = 2;
    user_data->direct_resource_offset = direct;
    user_data->direct_resource_count = static_cast<uint16_t>(direct_count);
    auto *semantics = reinterpret_cast<ShaderSemantic *>(memory + metadata_offset + 0x200);
    semantics[0] = {.semantic = 0, .hardware_mapping = 10, .size_in_elements = 2};
    semantics[1] = {.semantic = 1, .hardware_mapping = 12, .size_in_elements = 1};
    ShaderMapUserData(vertex_address,
                      {.type = Prospero::ShaderBinaryType::kGs,
                       .user_data = user_data,
                       .input_semantics = semantics,
                       .num_input_semantics = 2,
                       .code_size_bytes = static_cast<uint32_t>(vertex_code.size() * sizeof(u32))});
    ShaderMapUserData(pixel_address,
                      {.type = Prospero::ShaderBinaryType::kPs,
                       .code_size_bytes = static_cast<uint32_t>(pixel_code.size() * sizeof(u32))});

    // Quads that overlap their neighbours at depths of no order; every fifth piece's indices count
    // from its own base vertex.
    auto *vertices = reinterpret_cast<float *>(memory + data_offset);
    std::array<uint16_t, pieces * piece_indices> short_indices{};
    std::array<u32, pieces * piece_indices> long_indices{};
    std::array<KytyGpuDrawRange, pieces> all{};
    auto *places = reinterpret_cast<float *>(memory + places_offset);
    u32 instances = 0;
    for (u32 k = 0; k < pieces; k++) {
      const float x = -1.0f + 0.19f * static_cast<float>(k % 10u);
      const float y = -1.0f + 0.35f * static_cast<float>(k / 10u);
      for (u32 v = 0; v < 4; v++) {
        *vertices++ = x + ((v & 1u) != 0 ? 0.3f : 0.0f);
        *vertices++ = y + ((v & 2u) != 0 ? 0.5f : 0.0f);
        *vertices++ = static_cast<float>(1u + (k * 37u) % 64u) / 66.0f;
      }
      const bool own_base = k % 5u == 3u;
      constexpr std::array<u32, piece_indices> quad{0, 1, 2, 2, 1, 3};
      for (u32 i = 0; i < piece_indices; i++) {
        long_indices[k * piece_indices + i] = quad[i] + (own_base ? 0u : k * 4u);
        short_indices[k * piece_indices + i] = static_cast<uint16_t>(long_indices[k * piece_indices + i]);
      }
      // Every seventh piece has a copy.
      const u32 copies = k % 7u == 2u ? 2u : 1u;
      all[k] = {.first_index = k * piece_indices,
                .index_count = piece_indices,
                .base_vertex = own_base ? static_cast<int32_t>(k * 4u) : 0,
                .first_instance = instances,
                .instances = copies};
      for (u32 c = 0; c < copies; c++) {
        *places++ = 0.02f * static_cast<float>(k % 9u) + 0.4f * static_cast<float>(c);
      }
      instances += copies;
    }
    std::memcpy(memory + indices_offset, short_indices.data(), sizeof(short_indices));
    std::memcpy(memory + indices_offset + 0x800, long_indices.data(), sizeof(long_indices));
    // A table for each piece, whose instances begin at its first.
    for (u32 k = 0; k < pieces; k++) {
      auto *sharps = reinterpret_cast<u32 *>(memory + tables_offset + k * table_size);
      const auto sharp = [&](u32 word, uint64_t address, u32 stride, u32 records, bool pair) {
        sharps[word + 0] = static_cast<u32>(address);
        sharps[word + 1] = static_cast<u32>(address >> 32u) | (stride << 16u);
        sharps[word + 2] = records;
        sharps[word + 3] = DstSel(4, pair ? 5 : 0, 0, 1) |
                           (BufferFormat(pair ? Prospero::BufferFormat::k32_32Float
                                              : Prospero::BufferFormat::k32Float)
                            << 12u);
      };
      sharp(0, base + data_offset, 12, pieces * 4u, true);
      sharp(4, base + data_offset + 8u, 12, pieces * 4u, false);
      sharp(16, base + places_offset + all[k].first_instance * 4u, 4, instances - all[k].first_instance,
            false);
      sharps[8] = 0;
      sharps[9] = 1;
    }
    const auto vertex_words = [&](const KytyGpuDrawRange &range) {
      const auto piece = std::ranges::find(all, range.first_instance, &KytyGpuDrawRange::first_instance);
      const auto table = base + tables_offset + static_cast<uint64_t>(piece - all.begin()) * table_size;
      const auto attributes = table + 0x20u;
      return std::array<u32, 4>{static_cast<u32>(table), static_cast<u32>(table >> 32u),
                                static_cast<u32>(attributes), static_cast<u32>(attributes >> 32u)};
    };
    const std::array<float, 2> constants{0.25f, 0.5f};
    std::vector<u32> pixel_words;
    for (u32 c = 0; c < 2; c++) {
      const auto address = base + constants_offset + uint64_t{c} * 0x104u;
      std::memcpy(memory + (address - base), &constants[c], sizeof(float));
      ShaderBufferResource sharp{};
      sharp.UpdateAddress48(address);
      sharp.fields[2] = 4;
      sharp.fields[3] = DstSel(4, 5, 6, 7) |
                        (static_cast<u32>(Prospero::BufferFormat::k32UInt) << 12u) |
                        (3u << 28u); // bounds in bytes
      pixel_words.insert(pixel_words.end(), std::begin(sharp.fields), std::end(sharp.fields));
    }

    // One packet: `separate` ranges as draws of their own, then draws of the given range counts.
    const auto packet = [&](std::span<const KytyGpuDrawRange> ranges, std::span<const u32> draws,
                            bool long_type = false) {
      DrawGroupWriter group(false);
      const auto indices = base + indices_offset + (long_type ? 0x800u : 0u);
      u32 next = 0;
      for (u32 d = 0; d < draws.size(); d++) {
        KytyGpuDrawRow row{};
        const auto leader = ranges[next];
        row.sets = KYTY_GPU_DRAW_FIRST_VERTEX | KYTY_GPU_DRAW_INSTANCES;
        row.instances = leader.instances;
        if (d == 0) {
          row.sets |= KYTY_GPU_DRAW_INDEX_BASE | KYTY_GPU_DRAW_INDEX_COUNT |
                      KYTY_GPU_DRAW_INDEX_TYPE;
          row.index_base[0] = static_cast<u32>(indices);
          row.index_base[1] = static_cast<u32>(indices >> 32u);
          row.index_count = pieces * piece_indices;
          row.index_type = long_type ? 1 : 0;
        }
        if (draws[d] == 0) {
          const auto &range = ranges[next++];
          row.first_vertex = static_cast<u32>(range.base_vertex);
          row.draw[0] = row.draw[2] = range.index_count;
          row.draw[1] = range.first_index;
        } else {
          row.sets |= KYTY_GPU_DRAW_RANGES;
          std::vector<KytyGpuDrawRange> joined;
          for (auto range: ranges.subspan(next, draws[d])) {
            range.first_instance -= leader.first_instance;
            joined.push_back(range);
          }
          row.draw[1] = group.AddRanges(joined);
          row.draw[2] = draws[d];
          next += draws[d];
        }
        group.Add(row, vertex_words(leader), pixel_words);
      }
      std::vector<u32> stream;
      group.AppendTo(stream);
      return stream;
    };

    const auto context_owner = MakeRenderContext();
    auto &context = *context_owner;
    context.InitializeGpu(nullptr);
    LibKernel::Memory::InstallGpuResources(&context);
    context.GetGpu().SendCommandSync(Libs::Graphics::ServiceKind::Harness, [&] {
      GraphicsInitJmpTables();
      CommandProcessor processor(context, 0);
      processor.Reset();
      processor.BufferInit();
      context.MapMemory(base, allocation_size);
      auto &scheduler = context.GetCommandScheduler();
      auto &executor = context.GetRenderExecutor();
      auto &texture_cache = context.GetTextureCache();
      auto &registers = processor.GetCtx();
      auto &shaders = processor.GetShCtx();
      registers.SetViewportTransformControl(0x300);
      registers.SetViewportScaleOffset(0, extent / 2, extent / 2, extent / 2, extent / 2, 1, 0);
      registers.SetViewportZMax(0, 1);
      registers.SetScreenScissor(0, 0, extent, extent);
      registers.SetWindowScissor(0, 0, extent, extent, false);
      registers.SetGenericScissor(0, 0, extent, extent, false);
      registers.SetViewportScissor(0, 0, 0, extent, extent, false);
      registers.SetRenderTargetMask(0xff);
      registers.SetShaderMask(0xff);
      registers.SetPsInControl(0x8001);
      registers.SetPsInputEna(2);
      registers.SetPsInputAddr(2);
      registers.SetPsInputSettings(0, 0);
      for (u32 slot = 0; slot < 2; slot++) {
        registers.SetColorBase(slot, {.addr = base + (slot == 0 ? color_offset : motion_offset)});
        registers.SetColorInfo(slot, {.format = Prospero::ChannelLayout::k32_32_32_32,
                                      .channel_type = Prospero::ChannelType::kFloat,
                                      .channel_order = Prospero::ChannelOrder::kStandard});
        registers.SetColorAttrib2(slot, {.height = extent - 1, .width = extent - 1});
        registers.SetColorAttrib3(slot, {.tile_mode = Prospero::TileMode::kLinear, .dimension = 1});
        registers.SetTargetOutputMode(slot, 4);
        // Added up, so that a piece drawn twice or in another order shows.
        auto blend = registers.GetBlendControl(slot);
        blend.enable = true;
        blend.color_srcblend = blend.color_destblend = blend.alpha_srcblend =
            blend.alpha_destblend = static_cast<uint8_t>(Prospero::BlendFactor::kOne);
        registers.SetBlendControl(slot, blend);
        auto target_info = registers.GetRenderTarget(slot).info;
        target_info.blend_bypass = false;
        registers.SetColorInfo(slot, target_info);
      }
      HW::DepthRenderTarget depth_target{};
      depth_target.z_info = HW::DepthZInfo::Decode(0x22900983u);
      depth_target.stencil_info = HW::DepthStencilInfo::Decode(0x00100980u);
      depth_target.z_read_base_addr = base + depth_offset;
      depth_target.z_write_base_addr = base + depth_offset;
      depth_target.htile_data_base_addr = base + htile_offset;
      depth_target.size = {extent - 1, extent - 1, true};
      registers.SetDepthRenderTarget(depth_target);
      HW::DepthControl depth_control{};
      depth_control.z_enable = true;
      depth_control.z_write_enable = true;
      depth_control.zfunc = static_cast<uint8_t>(vk::CompareOp::eLess);
      registers.SetDepthControl(depth_control);
      processor.GetUcfg().SetPrimitiveType(Prospero::PrimitiveType::kTriList);
      shaders.SetEsShaderBase(vertex_address);
      shaders.SetPsShaderBase(pixel_address);
      shaders.SetGsShaderResource2({.user_sgpr = 4});
      shaders.SetPsShaderResource2({.user_sgpr = 8});

      std::array<ImageId, 2> targets{};
      for (u32 slot = 0; slot < 2; slot++) {
        RenderColorInfo color{};
        RenderExecutorTestAccess::ResolveRenderColorTarget(executor, scheduler.Current(), color, slot);
        targets[slot] = color.image_id;
      }
      RenderDepthInfo depth{};
      RenderExecutorTestAccess::ResolveRenderDepthTarget(executor, scheduler.Current(), depth);
      Require(name, "targets", targets[0] && targets[1] && depth.image_id, "a target was not created");
      const auto clear = [&] {
        for (const auto target: targets) {
          TextureCacheTestAccess::ClearImage(texture_cache, scheduler.Current(), target,
                                             {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}, {});
        }
        vk::ClearValue one{};
        one.depthStencil.depth = 1.0f;
        TextureCacheTestAccess::ClearImage(texture_cache, scheduler.Current(), depth.image_id,
                                           {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1}, one);
      };
      uint64_t instructions_spent = 0;
      const Common::ThreadInstructionCounter instructions;
      const auto run = [&](const std::vector<u32> &stream, bool threaded) {
        const auto before = instructions.Read();
        Pm4Execution execution;
        bool complete = false;
        if (threaded) {
          CpSeq::Sequencer sequencer(processor);
          processor.AttachSequencer(&sequencer);
          sequencer.Start();
          processor.BufferInit();
          CpSeq::Intake intake;
          intake.sequence = 1;
          intake.commands = stream;
          sequencer.Admit(intake);
          bool handoff = false;
          for (u32 slice = 0; slice < 100000 && !complete && !handoff; slice++) {
            complete = processor.ResolveSubmission(execution, 1, stream, handoff) ==
                       Pm4ProcessResult::Complete;
          }
          sequencer.Stop();
          processor.DetachSequencer();
          processor.BufferInit();
        } else {
          complete = processor.Process(execution, stream) == Pm4ProcessResult::Complete;
          processor.BufferFlush();
        }
        instructions_spent = instructions.Read() - before;
        Require(name, "stream", complete, "the draw stream did not complete");
      };
      struct Picture {
        std::array<std::vector<u32>, 3> planes; // colour, motion, depth
        bool operator==(const Picture &) const = default;
      };
      const auto draw = [&](const std::vector<u32> &stream, bool threaded) {
        clear();
        run(stream, threaded);
        return Picture{{ReadCachedTexel(name, context, targets[0], {}, {extent, extent, 1}),
                        ReadCachedTexel(name, context, targets[1], {}, {extent, extent, 1}),
                        ReadCachedTexel(name, context, depth.image_id, {}, {extent, extent, 1})}};
      };
      const std::vector<u32> each(pieces, 0);
      const bool threads = CpSeq::ConfiguredMode() == CpSeq::Mode::Thread;
      // The first draw loads the targets from the empty guest memory, over what was cleared.
      (void)draw(packet(all, each), false);
      const auto whole = draw(packet(all, each), false);
      const auto covered = std::ranges::count_if(whole.planes[2], [](u32 word) { return word != 0x3f800000u && word != 0; });
      Require(name, "piece by piece", covered > extent * extent / 2,
              "the pieces cover " + std::to_string(covered) + " pixels");
      const auto same = [&](const char *what, const std::vector<u32> &stream, const Picture &wanted) {
        for (const bool threaded: {false, true}) {
          if (threaded && !threads) {
            continue;
          }
          const auto drawn = draw(stream, threaded);
          constexpr std::array<const char *, 3> planes{"colour", "motion", "depth"};
          for (u32 p = 0; p < planes.size(); p++) {
            const auto &is = drawn.planes[p];
            const auto &was = wanted.planes[p];
            if (is == was) {
              continue;
            }
            u32 differ = 0;
            for (size_t i = 0; i < is.size(); i++) {
              differ += is[i] != was[i] ? 1u : 0u;
            }
            const auto at = static_cast<size_t>(std::ranges::mismatch(is, was).in1 - is.begin());
            Require(name, what, false,
                    std::format("{} differs from the pieces drawn one by one{} in {} of {} numbers, "
                                "first number {}: {} for {}",
                                planes[p], threaded ? " (sequencer)" : "", differ, is.size(), at,
                                std::bit_cast<float>(is[at]), std::bit_cast<float>(was[at])));
          }
        }
      };
      same("one draw of all pieces", packet(all, std::array{pieces}), whole);
      same("32-bit indices", packet(all, std::array{pieces}, true), whole);
      same("ranges beside a plain draw", packet(all, std::array{24u, 0u, 25u}), whole);
      same("ranges after plain draws of their state", packet(all, std::array{0u, 0u, 3u, 0u, 1u, 0u, 43u}), whole);

      std::vector<KytyGpuDrawRange> fewer(all.begin(), all.end());
      fewer.erase(fewer.begin() + 20);
      const auto gap = draw(packet(fewer, std::span(each).first(fewer.size())), false);
      Require(name, "piece left out", gap != whole, "the piece left out was not seen anyway");
      same("one draw without a piece", packet(fewer, std::array{pieces - 1u}), gap);

      std::vector<KytyGpuDrawRange> beyond(all.begin(), all.end());
      beyond.insert(beyond.begin() + 20, {pieces * piece_indices - 3u, piece_indices, 0, all[20].first_instance, 1});
      beyond.insert(beyond.begin() + 30, {UINT32_MAX - 1u, piece_indices, 0, all[20].first_instance, 1});
      same("ranges past the index buffer", packet(beyond, std::array{pieces + 2u}), whole);
      const std::vector<KytyGpuDrawRange> outside{{pieces * piece_indices, 3u, 0, 0, 1}};
      clear();
      const auto empty = draw({}, false);
      same("only a range past the index buffer", packet(outside, std::array{1u}), empty);

      if (price && instructions.Valid()) {
        // The same bytes again and again, as many packets as make the spread small.
        constexpr u32 repeats = 64;
        const auto cost = [&](const std::vector<u32> &stream) {
          std::vector<u32> many;
          for (u32 i = 0; i < repeats; i++) {
            many.insert(many.end(), stream.begin(), stream.end());
          }
          uint64_t least = UINT64_MAX;
          for (u32 round = 0; round < 9; round++) {
            clear();
            run(many, false);
            scheduler.Finish();
            least = std::min(least, instructions_spent);
          }
          return static_cast<double>(least) / repeats;
        };
        const auto one = cost(packet(std::span(all).first(1), std::array{1u}));
        const auto joined = cost(packet(all, std::array{pieces}));
        const auto separate = cost(packet(all, each));
        std::printf("[bench]   %-32s CP instructions:u a packet: 1 draw of 1 range %.0f, 1 draw of %u "
                    "ranges %.0f, %u draws %.0f; a range %.1f, a further draw %.0f\n",
                    name, one, pieces, joined, pieces, separate, (joined - one) / (pieces - 1u),
                    (separate - one) / (pieces - 1u));
      }
      RenderExecutorTestAccess::ResetBindings(executor);
      context.UnmapMemory(base, allocation_size);
      scheduler.Finish();
    });
    LibKernel::Memory::InstallGpuResources(nullptr);
    context.ShutdownGpu();
    Require(name, "unmap direct backing",
            Libs::LibKernel::Memory::KernelMunmap(base, allocation_size) == 0,
            "the mapping was not released");
    Require(name, "release direct backing",
            Libs::LibKernel::Memory::KernelReleaseDirectMemory(direct_offset, allocation_size) == 0,
            "the allocation was not released");
    std::printf("[gpu]     %-32s ok\n", name);
  }
