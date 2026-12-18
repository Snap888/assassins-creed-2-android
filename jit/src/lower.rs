            Mnemonic::Jg | Mnemonic::Setg | Mnemonic::Cmovg => 15,
            _ => return None,
        })
    }

    fn emit_tail(&mut self, target_va: Value) {
        self.flush_state_to_cpu(true);
        self.b.ins().return_(&[target_va]);
    }

    fn emit_backedge_yield(&mut self) {
        // Poll the cooperative scheduler every 16 backward branches. The AC2 trace
        // still shows 300-632 ms gaps in DirectSound Unlock despite the 128-
        // branch poll: long Bink decode/render loops are monopolising the
        // global guest-machine lock. YieldCheck only hands off when a guest
        // waiter exists, so tighter polling targets contention without adding
        // host sleeps or changing audio sample timing.
        let cnt = self.b.ins().load(types::I32, mf_trusted(), self.cpu, 72); // c_backedges
        let ncnt = self.b.ins().iadd_imm(cnt, 1);
        self.b.ins().store(mf_trusted(), ncnt, self.cpu, 72);
        let masked = self.b.ins().band_imm(ncnt, 0x0F);
        let do_yield = self.b.create_block();
        let cont = self.b.create_block();
        self.b.ins().brif(masked, cont, &[], do_yield, &[]);
        self.b.switch_to_block(do_yield);
        self.b.seal_block(do_yield);
        let gv = self.helper_gv(HelperId::YieldCheck);
        let fptr = self.b.ins().symbol_value(types::I64, gv);
        self.b.ins().call_indirect(self.sig_cpu_only, fptr, &[self.cpu]);
        self.b.ins().jump(cont, &[]);
        self.b.switch_to_block(cont);
        self.b.seal_block(cont);
    }

    /// Lower one x86-32 instruction. Returns `Ok(true)` if the basic block terminated.
    pub(crate) fn lower_insn(&mut self, ins: &Instruction) -> Result<bool, String> {