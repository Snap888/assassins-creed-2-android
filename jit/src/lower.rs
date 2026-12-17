#![allow(deprecated)]
//! `iced-x86` (32-bit IA-32) -> Cranelift IR compiler for Assassin's Creed Lazy JIT.
//! Compiles to native ARM64 on Android and native x86-64 on Linux host.

use crate::cpu::*;
use crate::decoder::DecodedFunction;
use crate::helpers::{helper_address, HelperId, HELPER_COUNT};
use cranelift_codegen::binemit::Reloc;
use cranelift_codegen::ir::condcodes::{FloatCC, IntCC};
use cranelift_codegen::ir::types;
use cranelift_codegen::ir::{
    AbiParam, Block, ExternalName, GlobalValue, GlobalValueData, InstBuilder, MachMemFlags,
    Signature, UserExternalName, UserFuncName, Value,
};
use cranelift_codegen::isa::CallConv;
use cranelift_codegen::settings::{self, Configurable};
use cranelift_codegen::{Context, RelocTarget};
use cranelift_frontend::{FunctionBuilder, FunctionBuilderContext, Variable};
use iced_x86::{
    FlowControl, Instruction, InstructionInfoFactory, Mnemonic, OpAccess, OpKind, Register,
    RflagsBits,
};
use std::collections::HashMap;
use std::sync::OnceLock;

const ALL_ARITH_FLAGS: u32 =
    RflagsBits::CF | RflagsBits::PF | RflagsBits::AF | RflagsBits::ZF | RflagsBits::SF | RflagsBits::OF;

#[derive(Debug)]
pub struct CompiledCode {
    pub bytes: Vec<u8>,
    pub relocs: Vec<(u32, u16)>,
}

/// Patch all `Abs8` helper relocations in `code` to current-process function addresses.
pub fn patch_relocs(code: &mut [u8], relocs: &[(u32, u16)]) -> Result<(), String> {
    for &(off, id) in relocs {
        let addr = helper_address(id).ok_or_else(|| format!("unknown helper id {id}"))?;
        let i = off as usize;
        if i + 8 > code.len() {
            return Err(format!("reloc offset {off} out of bounds (len={})", code.len()));
        }
        code[i..i + 8].copy_from_slice(&addr.to_le_bytes());
    }
    Ok(())
}

fn host_isa() -> &'static dyn cranelift_codegen::isa::TargetIsa {
    static ISA: OnceLock<std::sync::Arc<dyn cranelift_codegen::isa::TargetIsa>> = OnceLock::new();
    ISA.get_or_init(|| {
        let mut fb = settings::builder();
        fb.set("opt_level", "speed").unwrap();
        // `is_pic = false` keeps internal branches PC-relative while emitting exact
        // `Reloc::Abs8` 8-byte helper slots for colocated=false symbols (ASLR-safe disk cache).
        fb.set("is_pic", "false").unwrap();
        #[allow(unused_mut)]
        let mut isa_builder = cranelift_codegen::isa::lookup(target_lexicon::Triple::host())
            .expect("unsupported host arch");
        #[cfg(target_arch = "x86_64")]
        {
            let _ = isa_builder.enable("has_sse3");
            let _ = isa_builder.enable("has_ssse3");
            let _ = isa_builder.enable("has_sse41");
            let _ = isa_builder.enable("has_sse42");
            let _ = isa_builder.enable("has_popcnt");
        }
        let flags = settings::Flags::new(fb);
        isa_builder
            .finish(flags)
            .expect("failed to build host TargetIsa")
    })
    .as_ref()
}

#[inline]
pub(crate) fn mf_trusted() -> MachMemFlags {
    MachMemFlags::trusted()
}

#[inline]
pub(crate) fn mf_xmm() -> MachMemFlags {
    MachMemFlags::new().with_notrap()
}

/// Map an iced-x86 32-bit/16-bit/8-bit GPR to `(x86_reg_index 0..8, width_bytes 1|2|4, is_high_byte)`.
pub(crate) fn gpr_info(reg: Register) -> Option<(usize, u32, bool)> {
    use Register::*;
    Some(match reg {
        EAX => (0, 4, false), AX => (0, 2, false), AL => (0, 1, false), AH => (0, 1, true),
        ECX => (1, 4, false), CX => (1, 2, false), CL => (1, 1, false), CH => (1, 1, true),
        EDX => (2, 4, false), DX => (2, 2, false), DL => (2, 1, false), DH => (2, 1, true),
        EBX => (3, 4, false), BX => (3, 2, false), BL => (3, 1, false), BH => (3, 1, true),
        ESP => (4, 4, false), SP => (4, 2, false),
        EBP => (5, 4, false), BP => (5, 2, false),
        ESI => (6, 4, false), SI => (6, 2, false),
        EDI => (7, 4, false), DI => (7, 2, false),
        _ => return Option::None,
    })
}

#[derive(Copy, Clone, Debug)]
struct FunctionUsage {
    used_gprs: u8,
    written_gprs: u8,
    used_xmms: u8,
    written_xmms: u8,
    uses_flags: bool,
    writes_flags: bool,
    uses_df: bool,
    has_calls: bool,
    entry_reads_flags: bool,
    entry_kills_arith: bool,
}

fn compute_function_usage(decoded: &DecodedFunction) -> FunctionUsage {
    let mut factory = InstructionInfoFactory::new();
    let mut used_gprs = 0u8;
    let mut written_gprs = 0u8;
    let mut used_xmms = 0u8;
    let mut written_xmms = 0u8;
    let mut uses_flags = false;
    let mut writes_flags = false;
    let mut uses_df = false;
    let mut has_calls = false;

    for ins in decoded.instructions.values() {
        let info = factory.info(ins);
        for ur in info.used_registers() {
            if let Some((idx, _, _)) = gpr_info(ur.register()) {
                let bit = 1u8 << idx;
                used_gprs |= bit;
                if matches!(
                    ur.access(),
                    OpAccess::Write | OpAccess::CondWrite | OpAccess::ReadWrite | OpAccess::ReadCondWrite
                ) {
                    written_gprs |= bit;
                }
            } else if let Some(idx) = crate::lower_fp::xmm_index(ur.register()) {
                let bit = 1u8 << idx;
                used_xmms |= bit;
                if matches!(
                    ur.access(),
                    OpAccess::Write | OpAccess::CondWrite | OpAccess::ReadWrite | OpAccess::ReadCondWrite
                ) {
                    written_xmms |= bit;
                }
            }
        }
        if let Some((idx, _, _)) = gpr_info(ins.memory_base()) {
            used_gprs |= 1u8 << idx;
        }
        if let Some((idx, _, _)) = gpr_info(ins.memory_index()) {
            used_gprs |= 1u8 << idx;
        }
        for op in 0..ins.op_count() {
            if ins.op_kind(op) == OpKind::Register {
                if let Some((idx, _, _)) = gpr_info(ins.op_register(op)) {
                    used_gprs |= 1u8 << idx;
                    if op == 0 || matches!(ins.mnemonic(), Mnemonic::Xchg | Mnemonic::Xadd) {
                        written_gprs |= 1u8 << idx;
                    }
                } else if let Some(idx) = crate::lower_fp::xmm_index(ins.op_register(op)) {
                    used_xmms |= 1u8 << idx;
                    if op == 0
                        && !matches!(
                            ins.mnemonic(),
                            Mnemonic::Comiss | Mnemonic::Ucomiss | Mnemonic::Comisd | Mnemonic::Ucomisd
                        )
                    {
                        written_xmms |= 1u8 << idx;
                    }
                }
            }
        }
        let m = ins.mnemonic();
        match m {
            Mnemonic::Fxsave | Mnemonic::Fxrstor => {
                used_xmms = 0xFF;
                written_xmms = 0xFF;
            }
            Mnemonic::Std | Mnemonic::Cld => {
                uses_df = true;
            }
            Mnemonic::Call => {
                has_calls = true;
                used_gprs |= 1 << 4;
                written_gprs |= 1 << 4;
            }
            Mnemonic::Push | Mnemonic::Pop | Mnemonic::Pushfd | Mnemonic::Popfd | Mnemonic::Pushf
            | Mnemonic::Popf | Mnemonic::Ret | Mnemonic::Retf => {
                used_gprs |= 1 << 4;
                written_gprs |= 1 << 4;
            }
            Mnemonic::Pushad | Mnemonic::Pusha | Mnemonic::Popad | Mnemonic::Popa => {
                used_gprs = 0xFF;
                written_gprs = 0xFF;
            }
            Mnemonic::Leave | Mnemonic::Enter => {
                used_gprs |= (1 << 4) | (1 << 5);
                written_gprs |= (1 << 4) | (1 << 5);
            }
            Mnemonic::Mul | Mnemonic::Imul | Mnemonic::Div | Mnemonic::Idiv | Mnemonic::Rdtsc => {
                used_gprs |= (1 << 0) | (1 << 2);
                written_gprs |= (1 << 0) | (1 << 2);
            }
            Mnemonic::Cpuid => {
                used_gprs |= 0x0F;
                written_gprs |= 0x0F;
            }
            Mnemonic::Cmpxchg => {
                used_gprs |= 1 << 0;
                written_gprs |= 1 << 0;
            }
            Mnemonic::Cmpxchg8b => {
                used_gprs |= 0x0F;
                written_gprs |= (1 << 0) | (1 << 2);
            }
            Mnemonic::Cbw | Mnemonic::Cwde | Mnemonic::Lahf | Mnemonic::Salc => {
                used_gprs |= 1 << 0;
                written_gprs |= 1 << 0;
            }
            Mnemonic::Cwd | Mnemonic::Cdq => {
                used_gprs |= (1 << 0) | (1 << 2);
                written_gprs |= 1 << 2;
            }
            Mnemonic::Sahf => {
                used_gprs |= 1 << 0;
            }
            Mnemonic::Xlatb => {
                used_gprs |= (1 << 0) | (1 << 3);
                written_gprs |= 1 << 0;
            }
            Mnemonic::Movsb | Mnemonic::Movsw | Mnemonic::Movsd | Mnemonic::Stosb | Mnemonic::Stosw
            | Mnemonic::Stosd | Mnemonic::Lodsb | Mnemonic::Lodsw | Mnemonic::Lodsd | Mnemonic::Cmpsb
            | Mnemonic::Cmpsw | Mnemonic::Cmpsd | Mnemonic::Scasb | Mnemonic::Scasw | Mnemonic::Scasd => {
                let is_sse = (ins.op_count() >= 1 && ins.op0_kind() == OpKind::Register)
                    || (ins.op_count() >= 2 && ins.op1_kind() == OpKind::Register);
                if !is_sse {
                    used_gprs |= (1 << 0) | (1 << 1) | (1 << 6) | (1 << 7);
                    written_gprs |= (1 << 0) | (1 << 1) | (1 << 6) | (1 << 7);
                    uses_flags = true;
                    writes_flags = true;
                    uses_df = true;
                }
            }
            Mnemonic::Jecxz | Mnemonic::Jcxz => used_gprs |= 1 << 1,
            Mnemonic::Loop | Mnemonic::Loope | Mnemonic::Loopne => {
                used_gprs |= 1 << 1;
                written_gprs |= 1 << 1;
                uses_flags = true;
            }
            Mnemonic::Fnstsw | Mnemonic::Fstsw => {
                used_gprs |= 1 << 0;
                written_gprs |= 1 << 0;
            }
            Mnemonic::Maskmovq | Mnemonic::Maskmovdqu => {
                used_gprs |= 1 << 7;
            }
            _ => {}
        }
        if ins.rflags_read() != 0
            || matches!(
                m,
                Mnemonic::Pushfd | Mnemonic::Pushf | Mnemonic::Lahf | Mnemonic::Cmc | Mnemonic::Fcmovb
                | Mnemonic::Fcmove | Mnemonic::Fcmovbe | Mnemonic::Fcmovu | Mnemonic::Fcmovnb
                | Mnemonic::Fcmovne | Mnemonic::Fcmovnbe | Mnemonic::Fcmovnu | Mnemonic::Salc
            )
        {
            uses_flags = true;
        }
        if ins.rflags_modified() != 0
            || matches!(
                m,
                Mnemonic::Popfd | Mnemonic::Popf | Mnemonic::Sahf | Mnemonic::Clc | Mnemonic::Stc
                | Mnemonic::Cmc | Mnemonic::Cld | Mnemonic::Std | Mnemonic::Fcomi | Mnemonic::Fcomip
                | Mnemonic::Fucomi | Mnemonic::Fucomip | Mnemonic::Comiss | Mnemonic::Ucomiss
                | Mnemonic::Comisd | Mnemonic::Ucomisd | Mnemonic::Cmpxchg | Mnemonic::Cmpxchg8b
                | Mnemonic::Xadd
            )
        {
            writes_flags = true;
        }
        // External indirect branches may jump into a block that expects flags.
        if matches!(ins.flow_control(), FlowControl::IndirectBranch) {
            uses_flags = true;
            writes_flags = true;
        }
    }

    FunctionUsage {
        used_gprs,
        written_gprs,
        used_xmms,
        written_xmms,
        uses_flags,
        writes_flags,
        uses_df,
        has_calls,
        entry_reads_flags: true,
        entry_kills_arith: false,
    }
}

/// Backward dataflow liveness analysis for arithmetic flags (`CF|PF|AF|ZF|SF|OF`).
/// Returns `(live_after_per_pc, entry_live_in, entry_block_kills_all_arith)`.
fn compute_live_flags(decoded: &DecodedFunction) -> (HashMap<u32, u32>, u32, bool) {
    // Build per-block instruction lists and successors.
    let mut starts: Vec<u32> = decoded
        .block_starts
        .iter()
        .copied()
        .filter(|pc| decoded.instructions.contains_key(pc))
        .collect();
    starts.sort_unstable();
    let start_set: std::collections::HashSet<u32> = starts.iter().copied().collect();

    struct BlkInfo {
        pcs: Vec<u32>,
        succs: Vec<u32>,
        exits_fn: bool,
    }

    let mut blks: HashMap<u32, BlkInfo> = HashMap::with_capacity(starts.len());
    for &st in &starts {
        let mut pcs = Vec::new();
        let mut succs = Vec::new();
        let mut exits_fn = false;
        let mut pc = st;
        while let Some(ins) = decoded.instructions.get(&pc) {
            if pc != st && start_set.contains(&pc) {
                succs.push(pc);
                break;
            }
            pcs.push(pc);
            let next_pc = ins.next_ip() as u32;
            match ins.flow_control() {
                FlowControl::Next | FlowControl::XbeginXabortXend => {
                    pc = next_pc;
                    if !decoded.instructions.contains_key(&pc) {
                        exits_fn = true;
                        break;
                    }
                }
                FlowControl::UnconditionalBranch => {
                    if ins.op_count() == 1
                        && matches!(ins.op0_kind(), OpKind::NearBranch32 | OpKind::NearBranch16)
                    {
                        let t = ins.near_branch_target() as u32;
                        if start_set.contains(&t) {
                            succs.push(t);
                        } else {
                            exits_fn = true;
                        }
                    } else {
                        exits_fn = true;
                    }
                    break;
                }
                FlowControl::ConditionalBranch => {
                    let t = ins.near_branch_target() as u32;
                    if start_set.contains(&t) {
                        succs.push(t);
                    } else {
                        exits_fn = true;
                    }
                    if start_set.contains(&next_pc) {
                        succs.push(next_pc);
                    } else {
                        exits_fn = true;
                    }
                    break;
                }
                FlowControl::Call | FlowControl::IndirectCall => {
                    if start_set.contains(&next_pc) {
                        succs.push(next_pc);
                    } else {
                        exits_fn = true;
                    }
                    break;
                }
                _ => {
                    exits_fn = true;
                    break;
                }
            }
        }
        blks.insert(st, BlkInfo { pcs, succs, exits_fn });
    }

    let ins_read = |ins: &Instruction| -> u32 {
        let m = ins.mnemonic();
        if matches!(m, Mnemonic::Pushfd | Mnemonic::Pushf | Mnemonic::Lahf) {
            return ALL_ARITH_FLAGS;
        }
        if matches!(m, Mnemonic::Salc) {
            return RflagsBits::CF;
        }
        ins.rflags_read() & ALL_ARITH_FLAGS
    };
    let ins_kill = |ins: &Instruction| -> u32 {
        let m = ins.mnemonic();
        if matches!(m, Mnemonic::Popfd | Mnemonic::Popf) {
            return ALL_ARITH_FLAGS;
        }
        if m == Mnemonic::Sahf {
            return RflagsBits::CF | RflagsBits::PF | RflagsBits::AF | RflagsBits::ZF | RflagsBits::SF;
        }
        if matches!(ins.flow_control(), FlowControl::Call | FlowControl::IndirectCall) {
            return 0; // conservative across Win32/MSVC helper calls
        }
        (ins.rflags_written() | ins.rflags_cleared() | ins.rflags_set() | ins.rflags_undefined()) & ALL_ARITH_FLAGS
    };

    let mut live_in: HashMap<u32, u32> = HashMap::with_capacity(starts.len());
    let mut live_out: HashMap<u32, u32> = HashMap::with_capacity(starts.len());
    for &st in &starts {
        live_in.insert(st, 0);
        live_out.insert(st, 0);
    }

    let mut changed = true;
    let mut iter = 0;
    while changed && iter < 64 {
        changed = false;
        iter += 1;
        for &st in starts.iter().rev() {
            let info = &blks[&st];
            let mut out = if info.exits_fn { ALL_ARITH_FLAGS } else { 0 };
            for &s in &info.succs {
                out |= live_in.get(&s).copied().unwrap_or(ALL_ARITH_FLAGS);
            }
            let mut cur = out;
            for &pc in info.pcs.iter().rev() {
                let ins = &decoded.instructions[&pc];
                if !matches!(ins.flow_control(), FlowControl::Call | FlowControl::IndirectCall) {
                    cur = (cur & !ins_kill(ins)) | ins_read(ins);
                }
            }
            if live_out[&st] != out || live_in[&st] != cur {
                live_out.insert(st, out);
                live_in.insert(st, cur);
                changed = true;
            }
        }
    }

    let mut per_pc = HashMap::with_capacity(decoded.instructions.len());
    for &st in &starts {
        let info = &blks[&st];
        let mut cur = live_out[&st];
        for &pc in info.pcs.iter().rev() {
            per_pc.insert(pc, cur);
            let ins = &decoded.instructions[&pc];
            if !matches!(ins.flow_control(), FlowControl::Call | FlowControl::IndirectCall) {
                cur = (cur & !ins_kill(ins)) | ins_read(ins);
            }
        }
    }
    let entry_live_in = live_in.get(&decoded.entry).copied().unwrap_or(ALL_ARITH_FLAGS);
    let mut entry_killed = 0u32;
    if let Some(info) = blks.get(&decoded.entry) {
        for &pc in &info.pcs {
            let ins = &decoded.instructions[&pc];
            if matches!(ins.flow_control(), FlowControl::Call | FlowControl::IndirectCall) {
                break;
            }
            entry_killed |= ins_kill(ins);
        }
    }
    let entry_kills_arith = (entry_killed & ALL_ARITH_FLAGS) == ALL_ARITH_FLAGS;
    (per_pc, entry_live_in, entry_kills_arith)
}

#[derive(Clone, Copy)]
pub(crate) enum LastCmp {
    /// Result of `CMP a, b` or `SUB a, b` (operands already masked to `size` bytes: 1, 2, or 4).
    Sub { a: Value, b: Value, size: u32 },
    /// Result of `TEST`/`AND`/`OR`/`XOR` (`res` masked to `size` bytes; CF=0, OF=0).
    Logic { res: Value, size: u32 },
    /// Result of `UCOMISS`/`COMISS`/`UCOMISD`/`COMISD`/`FCOMI*` (`a`, `b` are F32 or F64).
    Fcmp { a: Value, b: Value },
}

pub(crate) struct Lowerer<'a, 'b> {
    pub(crate) b: &'a mut FunctionBuilder<'b>,
    pub(crate) cpu: Value,
    pub(crate) mem_base: Value,
    pub(crate) regs: [Variable; 8],
    pub(crate) xmms: [Variable; 8],
    pub(crate) tbl_base: Option<Value>,
    pub(crate) last_cmp: Option<LastCmp>,
    pub(crate) cf: Variable,
    pub(crate) zf: Variable,
    pub(crate) sf: Variable,
    pub(crate) of: Variable,
    pub(crate) pf: Variable,
    pub(crate) af: Variable,
    pub(crate) df: Variable,
    pub(crate) blocks: HashMap<u32, Block>,
    pub(crate) cur_live_flags: u32,
    usage: FunctionUsage,
    helper_gvs: [Option<GlobalValue>; HELPER_COUNT],
    pub(crate) sig_call_guest: cranelift_codegen::ir::SigRef,
    pub(crate) sig_jit_fn: cranelift_codegen::ir::SigRef,
    pub(crate) sig_div32: cranelift_codegen::ir::SigRef,
    pub(crate) sig_mul_ext: cranelift_codegen::ir::SigRef,
    pub(crate) sig_rep: cranelift_codegen::ir::SigRef,
    pub(crate) sig_cpu_only: cranelift_codegen::ir::SigRef,
    pub(crate) sig_cmpxchg: cranelift_codegen::ir::SigRef,
    pub(crate) sig_cmpxchg8b: cranelift_codegen::ir::SigRef,
    pub(crate) sig_xadd: cranelift_codegen::ir::SigRef,
    pub(crate) sig_u32_u32: cranelift_codegen::ir::SigRef,
    pub(crate) sig_unimpl: cranelift_codegen::ir::SigRef,
}

impl<'a, 'b> Lowerer<'a, 'b> {
    pub(crate) fn helper_gv(&mut self, id: HelperId) -> GlobalValue {
        let idx = id as usize;
        if let Some(gv) = self.helper_gvs[idx] {
            return gv;
        }
        let uref = self.b.func.declare_imported_user_function(UserExternalName {
            namespace: 0,
            index: id as u32,
        });
        let gv = self.b.create_global_value(GlobalValueData::Symbol {
            name: ExternalName::User(uref),
            offset: 0.into(),
            colocated: false,
            tls: false,
        });
        self.helper_gvs[idx] = Some(gv);
        gv
    }

    fn load_state_from_cpu(&mut self) {
        let zero = self.b.ins().iconst(types::I32, 0);
        for i in 0..8 {
            if (self.usage.used_gprs & (1 << i)) != 0 {
                let v = self.b.ins().load(types::I32, mf_trusted(), self.cpu, GPR_OFFSETS[i]);
                self.b.def_var(self.regs[i], v);
            } else {
                self.b.def_var(self.regs[i], zero);
            }
        }
        if self.usage.used_xmms != 0 {
            let z8 = self.b.ins().iconst(types::I8, 0);
            let zvec = self.b.ins().splat(types::I8X16, z8);
            for i in 0..8 {
                if (self.usage.used_xmms & (1 << i)) != 0 {
                    let v = self.b.ins().load(types::I8X16, mf_xmm(), self.cpu, OFF_XMM + (i as i32) * 16);
                    self.b.def_var(self.xmms[i], v);
                } else {
                    self.b.def_var(self.xmms[i], zvec);
                }
            }
        }
        if self.usage.has_calls {
            let tbl_gv = self.helper_gv(HelperId::MainTableSlots);
            self.tbl_base = Some(self.b.ins().symbol_value(types::I64, tbl_gv));
        }
        let need_entry_flags = self.usage.entry_reads_flags
            || self.usage.uses_df
            || (self.usage.writes_flags && !self.usage.entry_kills_arith);
        if need_entry_flags {
            self.reload_eflags_from_cpu();
        } else {
            self.b.def_var(self.cf, zero);
            self.b.def_var(self.zf, zero);
            self.b.def_var(self.sf, zero);
            self.b.def_var(self.of, zero);
            self.b.def_var(self.pf, zero);
            self.b.def_var(self.af, zero);
            self.b.def_var(self.df, zero);
        }
    }

    pub(crate) fn flush_xmms_to_cpu(&mut self) {
        if self.usage.written_xmms == 0 {
            return;
        }
        for i in 0..8 {
            if (self.usage.written_xmms & (1 << i)) != 0 {
                let v = self.b.use_var(self.xmms[i]);
                self.b.ins().store(mf_xmm(), v, self.cpu, OFF_XMM + (i as i32) * 16);
            }
        }
    }

    pub(crate) fn reload_xmms_from_cpu(&mut self) {
        if self.usage.used_xmms == 0 {
            return;
        }
        for i in 0..8 {
            if (self.usage.used_xmms & (1 << i)) != 0 {
                let v = self.b.ins().load(types::I8X16, mf_xmm(), self.cpu, OFF_XMM + (i as i32) * 16);
                self.b.def_var(self.xmms[i], v);
            }
        }
    }

    fn flush_state_to_cpu(&mut self, flush_arith_flags: bool) {
        for i in 0..8 {
            if (self.usage.written_gprs & (1 << i)) != 0 {
                let v = self.b.use_var(self.regs[i]);
                self.b.ins().store(mf_trusted(), v, self.cpu, GPR_OFFSETS[i]);
            }
        }
        self.flush_xmms_to_cpu();
        if (flush_arith_flags && self.usage.writes_flags) || self.usage.uses_df {
            self.flush_eflags_to_cpu();
        }
    }

    fn flush_all_touched_to_cpu(&mut self) {
        for i in 0..8 {
            if (self.usage.written_gprs & (1 << i)) != 0 {
                let v = self.b.use_var(self.regs[i]);
                self.b.ins().store(mf_trusted(), v, self.cpu, GPR_OFFSETS[i]);
            }
        }
        self.flush_xmms_to_cpu();
        if (self.cur_live_flags != 0 || self.usage.uses_df) && (self.usage.uses_flags || self.usage.writes_flags) {
            self.flush_eflags_to_cpu();
        }
    }

    fn reload_all_touched_from_cpu(&mut self) {
        for i in 0..8 {
            if (self.usage.used_gprs & (1 << i)) != 0 {
                let v = self.b.ins().load(types::I32, mf_trusted(), self.cpu, GPR_OFFSETS[i]);
                self.b.def_var(self.regs[i], v);
            }
        }
        self.reload_xmms_from_cpu();
        if (self.cur_live_flags != 0 || self.usage.uses_df) && (self.usage.uses_flags || self.usage.writes_flags) {
            self.reload_eflags_from_cpu();
        }
    }

    pub(crate) fn flush_eflags_to_cpu(&mut self) {
        let cf = self.b.use_var(self.cf);
        let pf = self.b.use_var(self.pf);
        let af = self.b.use_var(self.af);
        let zf = self.b.use_var(self.zf);
        let sf = self.b.use_var(self.sf);
        let df = self.b.use_var(self.df);
        let of = self.b.use_var(self.of);
        let mut fl = self.b.ins().band_imm(cf, 1);
        let t = self.b.ins().ishl_imm(pf, 2);
        fl = self.b.ins().bor(fl, t);
        let t = self.b.ins().ishl_imm(af, 4);
        fl = self.b.ins().bor(fl, t);
        let t = self.b.ins().ishl_imm(zf, 6);
        fl = self.b.ins().bor(fl, t);
        let t = self.b.ins().ishl_imm(sf, 7);
        fl = self.b.ins().bor(fl, t);
        let t = self.b.ins().ishl_imm(df, 10);
        fl = self.b.ins().bor(fl, t);
        let t = self.b.ins().ishl_imm(of, 11);
        fl = self.b.ins().bor(fl, t);
        self.b.ins().store(mf_trusted(), fl, self.cpu, OFF_EFLAGS);
    }

    pub(crate) fn reload_eflags_from_cpu(&mut self) {
        let fl = self.b.ins().load(types::I32, mf_trusted(), self.cpu, OFF_EFLAGS);
        let cf = self.b.ins().band_imm(fl, 1);
        let pf = self.b.ins().ushr_imm(fl, 2);
        let pf = self.b.ins().band_imm(pf, 1);
        let af = self.b.ins().ushr_imm(fl, 4);
        let af = self.b.ins().band_imm(af, 1);
        let zf = self.b.ins().ushr_imm(fl, 6);
        let zf = self.b.ins().band_imm(zf, 1);
        let sf = self.b.ins().ushr_imm(fl, 7);
        let sf = self.b.ins().band_imm(sf, 1);
        let df = self.b.ins().ushr_imm(fl, 10);
        let df = self.b.ins().band_imm(df, 1);
        let of = self.b.ins().ushr_imm(fl, 11);
        let of = self.b.ins().band_imm(of, 1);
        self.b.def_var(self.cf, cf);
        self.b.def_var(self.pf, pf);
        self.b.def_var(self.af, af);
        self.b.def_var(self.zf, zf);
        self.b.def_var(self.sf, sf);
        self.b.def_var(self.df, df);
        self.b.def_var(self.of, of);
    }

    #[inline]
    pub(crate) fn read_gpr32(&mut self, idx: usize) -> Value {
        self.b.use_var(self.regs[idx])
    }

    #[inline]
    pub(crate) fn write_gpr32(&mut self, idx: usize, v: Value) {
        self.b.def_var(self.regs[idx], v);
    }

    fn read_reg(&mut self, reg: Register) -> Value {
        if let Some((idx, size, hi)) = gpr_info(reg) {
            let full = self.read_gpr32(idx);
            match (size, hi) {
                (4, _) => full,
                (2, _) => self.b.ins().band_imm(full, 0xFFFF),
                (1, false) => self.b.ins().band_imm(full, 0xFF),
                (1, true) => {
                    let s = self.b.ins().ushr_imm(full, 8);
                    self.b.ins().band_imm(s, 0xFF)
                }
                _ => full,
            }
        } else {
            // Segment registers (rarely read, e.g. mov ax, fs)
            let v = match reg {
                Register::CS => 0x23,
                Register::FS => 0x53,
                _ => 0x2B,
            };
            self.b.ins().iconst(types::I32, v)
        }
    }

    fn write_reg(&mut self, reg: Register, val: Value) {
        let Some((idx, size, hi)) = gpr_info(reg) else {
            return;
        };
        match (size, hi) {
            (4, _) => self.write_gpr32(idx, val),
            (2, _) => {
                let old = self.read_gpr32(idx);
                let kept = self.b.ins().band_imm(old, 0xFFFF_0000u32 as i64);
                let lo = self.b.ins().band_imm(val, 0xFFFF);
                let nv = self.b.ins().bor(kept, lo);
                self.write_gpr32(idx, nv);
            }
            (1, false) => {
                let old = self.read_gpr32(idx);
                let kept = self.b.ins().band_imm(old, 0xFFFF_FF00u32 as i64);
                let lo = self.b.ins().band_imm(val, 0xFF);
                let nv = self.b.ins().bor(kept, lo);
                self.write_gpr32(idx, nv);
            }
            (1, true) => {
                let old = self.read_gpr32(idx);
                let kept = self.b.ins().band_imm(old, 0xFFFF_00FFu32 as i64);
                let lo = self.b.ins().band_imm(val, 0xFF);
                let hi_v = self.b.ins().ishl_imm(lo, 8);
                let nv = self.b.ins().bor(kept, hi_v);
                self.write_gpr32(idx, nv);
            }
            _ => {}
        }
    }

    /// Compute 32-bit offset EA without segment base (for LEA).
    fn compute_offset32(&mut self, ins: &Instruction) -> Value {
        let mut acc: Option<Value> = None;
        let base = ins.memory_base();
        if base != Register::None {
            if let Some((idx, _, _)) = gpr_info(base) {
                acc = Some(self.read_gpr32(idx));
            }
        }
        let index = ins.memory_index();
        if index != Register::None {
            if let Some((idx, _, _)) = gpr_info(index) {
                let mut iv = self.read_gpr32(idx);
                let scale = ins.memory_index_scale();
                if scale > 1 {
                    let sh = scale.trailing_zeros() as i64;
                    iv = self.b.ins().ishl_imm(iv, sh);
                }
                acc = Some(match acc {
                    Some(a) => self.b.ins().iadd(a, iv),
                    None => iv,
                });
            }
        }
        let disp = ins.memory_displacement32();
        if disp != 0 || acc.is_none() {
            acc = Some(match acc {
                Some(a) => self.b.ins().iadd_imm(a, disp as i32 as i64),
                None => self.b.ins().iconst(types::I32, disp as i64),
            });
        }
        acc.unwrap()
    }

    /// Compute full 32-bit guest linear address including FS:/GS: segment base.
    pub(crate) fn compute_ea32(&mut self, ins: &Instruction) -> Value {
        let mut ea = self.compute_offset32(ins);
        match ins.segment_prefix() {
            Register::FS => {
                let fs = self.b.ins().load(types::I32, mf_trusted(), self.cpu, OFF_FS_BASE);
                ea = self.b.ins().iadd(ea, fs);
            }
            Register::GS => {
                let gs = self.b.ins().load(types::I32, mf_trusted(), self.cpu, OFF_GS_BASE);
                ea = self.b.ins().iadd(ea, gs);
            }
            _ => {}
        }
        ea
    }

    #[inline]
    fn guest_to_host(&mut self, ea32: Value) -> Value {
        let ea64 = self.b.ins().uextend(types::I64, ea32);
        self.b.ins().iadd(self.mem_base, ea64)
    }

    #[inline]
    pub(crate) fn mem_host_ptr(&mut self, ins: &Instruction) -> Value {
        let ea = self.compute_ea32(ins);
        self.guest_to_host(ea)
    }

    fn load_mem_sized(&mut self, ptr: Value, size: u32) -> Value {
        match size {
            1 => self.b.ins().uload8(types::I32, mf_xmm(), ptr, 0),
            2 => self.b.ins().uload16(types::I32, mf_xmm(), ptr, 0),
            _ => self.b.ins().load(types::I32, mf_xmm(), ptr, 0),
        }
    }

    fn store_mem_sized(&mut self, ptr: Value, val: Value, size: u32) {
        match size {
            1 => {
                self.b.ins().istore8(mf_xmm(), val, ptr, 0);
            }
            2 => {
                self.b.ins().istore16(mf_xmm(), val, ptr, 0);
            }
            _ => {
                self.b.ins().store(mf_xmm(), val, ptr, 0);
            }
        }
    }

    fn op_size(&self, ins: &Instruction, op: u32) -> u32 {
        match ins.op_kind(op) {
            OpKind::Register => gpr_info(ins.op_register(op)).map(|(_, s, _)| s).unwrap_or(4),
            OpKind::Memory => {
                let s = ins.memory_size().size() as u32;
                if s == 0 { 4 } else { s.min(4) }
            }
            OpKind::Immediate8 => 1,
            OpKind::Immediate16 => 2,
            OpKind::Immediate32 => 4,
            OpKind::Immediate8to16 => 2,
            OpKind::Immediate8to32 => 4,
            _ => 4,
        }
    }

    fn read_op_sized(&mut self, ins: &Instruction, op: u32, size: u32) -> Value {
        match ins.op_kind(op) {
            OpKind::Register => self.read_reg(ins.op_register(op)),
            OpKind::Memory => {
                let ptr = self.mem_host_ptr(ins);
                self.load_mem_sized(ptr, size)
            }
            OpKind::Immediate8 => self.b.ins().iconst(types::I32, ins.immediate8() as i64),
            OpKind::Immediate16 => self.b.ins().iconst(types::I32, ins.immediate16() as i64),
            OpKind::Immediate32 => self.b.ins().iconst(types::I32, ins.immediate32() as i64),
            OpKind::Immediate8to16 => {
                let v = (ins.immediate8to16() as u16) as u32;
                self.b.ins().iconst(types::I32, v as i64)
            }
            OpKind::Immediate8to32 => {
                let v = ins.immediate8to32() as u32;
                self.b.ins().iconst(types::I32, v as i64)
            }
            _ => self.b.ins().iconst(types::I32, 0),
        }
    }

    pub(crate) fn read_op32(&mut self, ins: &Instruction, op: u32) -> Value {
        self.read_op_sized(ins, op, 4)
    }

    pub(crate) fn write_op_sized(&mut self, ins: &Instruction, op: u32, val: Value, size: u32) {
        match ins.op_kind(op) {
            OpKind::Register => self.write_reg(ins.op_register(op), val),
            OpKind::Memory => {
                let ptr = self.mem_host_ptr(ins);
                self.store_mem_sized(ptr, val, size);
            }
            _ => {}
        }
    }

    pub(crate) fn write_op32(&mut self, ins: &Instruction, op: u32, val: Value) {
        self.write_op_sized(ins, op, val, 4);
    }

    fn mask_val(&mut self, v: Value, size: u32) -> Value {
        match size {
            1 => self.b.ins().band_imm(v, 0xFF),
            2 => self.b.ins().band_imm(v, 0xFFFF),
            _ => v,
        }
    }

    fn sign_extend_to_32(&mut self, v: Value, size: u32) -> Value {
        match size {
            1 => {
                let t = self.b.ins().ireduce(types::I8, v);
                self.b.ins().sextend(types::I32, t)
            }
            2 => {
                let t = self.b.ins().ireduce(types::I16, v);
                self.b.ins().sextend(types::I32, t)
            }
            _ => v,
        }
    }

    fn push32(&mut self, val: Value) {
        let esp = self.read_gpr32(4);
        let nesp = self.b.ins().iadd_imm(esp, -4);
        self.write_gpr32(4, nesp);
        let ptr = self.guest_to_host(nesp);
        self.b.ins().store(mf_xmm(), val, ptr, 0);
    }

    fn push16(&mut self, val: Value) {
        let esp = self.read_gpr32(4);
        let nesp = self.b.ins().iadd_imm(esp, -2);
        self.write_gpr32(4, nesp);
        let ptr = self.guest_to_host(nesp);
        self.b.ins().istore16(mf_xmm(), val, ptr, 0);
    }

    fn pop32(&mut self) -> Value {
        let esp = self.read_gpr32(4);
        let ptr = self.guest_to_host(esp);
        let val = self.b.ins().load(types::I32, mf_xmm(), ptr, 0);
        let nesp = self.b.ins().iadd_imm(esp, 4);
        self.write_gpr32(4, nesp);
        val
    }

    fn pop16(&mut self) -> Value {
        let esp = self.read_gpr32(4);
        let ptr = self.guest_to_host(esp);
        let val = self.b.ins().uload16(types::I32, mf_xmm(), ptr, 0);
        let nesp = self.b.ins().iadd_imm(esp, 2);
        self.write_gpr32(4, nesp);
        val
    }

    // -------------------- Flag Computation (Dead-Flag Gated) --------------------

    fn set_szp(&mut self, res: Value, size: u32) {
        let live = self.cur_live_flags;
        let masked = self.mask_val(res, size);
        if (live & RflagsBits::ZF) != 0 {
            let z = self.b.ins().icmp_imm(IntCC::Equal, masked, 0);
            let zv = self.b.ins().uextend(types::I32, z);
            self.b.def_var(self.zf, zv);
        }
        if (live & RflagsBits::SF) != 0 {
            let sh = (size * 8 - 1) as i64;
            let s = self.b.ins().ushr_imm(masked, sh);
            let s = self.b.ins().band_imm(s, 1);
            self.b.def_var(self.sf, s);
        }
        if (live & RflagsBits::PF) != 0 {
            let lo = self.b.ins().band_imm(masked, 0xFF);
            let cnt = self.b.ins().popcnt(lo);
            let odd = self.b.ins().band_imm(cnt, 1);
            let even = self.b.ins().bxor_imm(odd, 1);
            self.b.def_var(self.pf, even);
        }
    }

    fn set_logic_flags(&mut self, res: Value, size: u32) {
        let live = self.cur_live_flags;
        self.set_szp(res, size);
        let zero = self.b.ins().iconst(types::I32, 0);
        if (live & RflagsBits::CF) != 0 {
            self.b.def_var(self.cf, zero);
        }
        if (live & RflagsBits::OF) != 0 {
            self.b.def_var(self.of, zero);
        }
        if (live & RflagsBits::AF) != 0 {
            self.b.def_var(self.af, zero);
        }
    }

    fn set_add_flags(&mut self, a: Value, b: Value, res: Value, cin: Option<Value>, size: u32, write_cf: bool) {
        let live = self.cur_live_flags;
        let ma = self.mask_val(a, size);
        let mb = self.mask_val(b, size);
        let mr = self.mask_val(res, size);
        self.set_szp(mr, size);

        if write_cf && (live & RflagsBits::CF) != 0 {
            let cf = if let Some(c) = cin {
                let a64 = self.b.ins().uextend(types::I64, ma);
                let b64 = self.b.ins().uextend(types::I64, mb);
                let c64 = self.b.ins().uextend(types::I64, c);
                let s = self.b.ins().iadd(a64, b64);
                let s = self.b.ins().iadd(s, c64);
                let hi = self.b.ins().ushr_imm(s, (size * 8) as i64);
                let hi = self.b.ins().ireduce(types::I32, hi);
                self.b.ins().band_imm(hi, 1)
            } else {
                let lt = self.b.ins().icmp(IntCC::UnsignedLessThan, mr, ma);
                self.b.ins().uextend(types::I32, lt)
            };
            self.b.def_var(self.cf, cf);
        }
        if (live & RflagsBits::OF) != 0 {
            let x1 = self.b.ins().bxor(ma, mb);
            let nx1 = self.b.ins().bnot(x1);
            let x2 = self.b.ins().bxor(ma, mr);
            let ov = self.b.ins().band(nx1, x2);
            let ov = self.b.ins().ushr_imm(ov, (size * 8 - 1) as i64);
            let ov = self.b.ins().band_imm(ov, 1);
            self.b.def_var(self.of, ov);
        }
        if (live & RflagsBits::AF) != 0 {
            let x = self.b.ins().bxor(ma, mb);
            let x = self.b.ins().bxor(x, mr);
            let af = self.b.ins().ushr_imm(x, 4);
            let af = self.b.ins().band_imm(af, 1);
            self.b.def_var(self.af, af);
        }
    }

    fn set_sub_flags(&mut self, a: Value, b: Value, res: Value, cin: Option<Value>, size: u32, write_cf: bool) {
        let live = self.cur_live_flags;
        let ma = self.mask_val(a, size);
        let mb = self.mask_val(b, size);
        let mr = self.mask_val(res, size);
        self.set_szp(mr, size);

        if write_cf && (live & RflagsBits::CF) != 0 {
            let cf = if let Some(c) = cin {
                let a64 = self.b.ins().uextend(types::I64, ma);
                let b64 = self.b.ins().uextend(types::I64, mb);
                let c64 = self.b.ins().uextend(types::I64, c);
                let rhs = self.b.ins().iadd(b64, c64);
                let lt = self.b.ins().icmp(IntCC::UnsignedLessThan, a64, rhs);
                self.b.ins().uextend(types::I32, lt)
            } else {
                let lt = self.b.ins().icmp(IntCC::UnsignedLessThan, ma, mb);
                self.b.ins().uextend(types::I32, lt)
            };
            self.b.def_var(self.cf, cf);
        }
        if (live & RflagsBits::OF) != 0 {
            let x1 = self.b.ins().bxor(ma, mb);
            let x2 = self.b.ins().bxor(ma, mr);
            let ov = self.b.ins().band(x1, x2);
            let ov = self.b.ins().ushr_imm(ov, (size * 8 - 1) as i64);
            let ov = self.b.ins().band_imm(ov, 1);
            self.b.def_var(self.of, ov);
        }
        if (live & RflagsBits::AF) != 0 {
            let x = self.b.ins().bxor(ma, mb);
            let x = self.b.ins().bxor(x, mr);
            let af = self.b.ins().ushr_imm(x, 4);
            let af = self.b.ins().band_imm(af, 1);
            self.b.def_var(self.af, af);
        }
    }

    /// Evaluate an x86 condition code (0..15) as a Cranelift boolean (`I8`), fusing directly with
    /// the preceding `CMP`/`SUB`/`TEST`/`AND`/`OR`/`XOR`/`UCOMI*`/`FCOMI*` in the same basic block
    /// so ARM64 emits `cmp + b.cc`/`fcmp + b.cc`/`csel` instead of materializing individual flag bits.
    pub(crate) fn eval_cc_bool(&mut self, cc: u8) -> Value {
        if let Some(cmp) = self.last_cmp {
            match cmp {
                LastCmp::Sub { a, b, size } => {
                    let direct = match cc {
                        2 => Some(self.b.ins().icmp(IntCC::UnsignedLessThan, a, b)),
                        3 => Some(self.b.ins().icmp(IntCC::UnsignedGreaterThanOrEqual, a, b)),
                        4 => Some(self.b.ins().icmp(IntCC::Equal, a, b)),
                        5 => Some(self.b.ins().icmp(IntCC::NotEqual, a, b)),
                        6 => Some(self.b.ins().icmp(IntCC::UnsignedLessThanOrEqual, a, b)),
                        7 => Some(self.b.ins().icmp(IntCC::UnsignedGreaterThan, a, b)),
                        12 => {
                            let sa = self.sign_extend_to_32(a, size);
                            let sb = self.sign_extend_to_32(b, size);
                            Some(self.b.ins().icmp(IntCC::SignedLessThan, sa, sb))
                        }
                        13 => {
                            let sa = self.sign_extend_to_32(a, size);
                            let sb = self.sign_extend_to_32(b, size);
                            Some(self.b.ins().icmp(IntCC::SignedGreaterThanOrEqual, sa, sb))
                        }
                        14 => {
                            let sa = self.sign_extend_to_32(a, size);
                            let sb = self.sign_extend_to_32(b, size);
                            Some(self.b.ins().icmp(IntCC::SignedLessThanOrEqual, sa, sb))
                        }
                        15 => {
                            let sa = self.sign_extend_to_32(a, size);
                            let sb = self.sign_extend_to_32(b, size);
                            Some(self.b.ins().icmp(IntCC::SignedGreaterThan, sa, sb))
                        }
                        _ => None,
                    };
                    if let Some(v) = direct {
                        return v;
                    }
                }
                LastCmp::Logic { res, size } => {
                    let direct = match cc {
                        4 | 6 => Some(self.b.ins().icmp_imm(IntCC::Equal, res, 0)),
                        5 | 7 => Some(self.b.ins().icmp_imm(IntCC::NotEqual, res, 0)),
                        8 | 12 => {
                            let s = self.sign_extend_to_32(res, size);
                            Some(self.b.ins().icmp_imm(IntCC::SignedLessThan, s, 0))
                        }
                        9 | 13 => {
                            let s = self.sign_extend_to_32(res, size);
                            Some(self.b.ins().icmp_imm(IntCC::SignedGreaterThanOrEqual, s, 0))
                        }
                        14 => {
                            let s = self.sign_extend_to_32(res, size);
                            Some(self.b.ins().icmp_imm(IntCC::SignedLessThanOrEqual, s, 0))
                        }
                        15 => {
                            let s = self.sign_extend_to_32(res, size);
                            Some(self.b.ins().icmp_imm(IntCC::SignedGreaterThan, s, 0))
                        }
                        _ => None,
                    };
                    if let Some(v) = direct {
                        return v;
                    }
                }
                LastCmp::Fcmp { a, b } => {
                    // x86 UCOMI/COMI/FCOMI truth table:
                    //   Unordered -> ZF=1, PF=1, CF=1
                    //   a < b     -> ZF=0, PF=0, CF=1
                    //   a == b    -> ZF=1, PF=0, CF=0
                    //   a > b     -> ZF=0, PF=0, CF=0
                    let direct = match cc {
                        2 => Some(self.b.ins().fcmp(FloatCC::UnorderedOrLessThan, a, b)),
                        3 => Some(self.b.ins().fcmp(FloatCC::GreaterThanOrEqual, a, b)),
                        4 => Some(self.b.ins().fcmp(FloatCC::UnorderedOrEqual, a, b)),
                        5 => Some(self.b.ins().fcmp(FloatCC::OrderedNotEqual, a, b)),
                        6 => Some(self.b.ins().fcmp(FloatCC::UnorderedOrLessThanOrEqual, a, b)),
                        7 => Some(self.b.ins().fcmp(FloatCC::GreaterThan, a, b)),
                        10 => Some(self.b.ins().fcmp(FloatCC::Unordered, a, b)),
                        11 => Some(self.b.ins().fcmp(FloatCC::Ordered, a, b)),
                        _ => None,
                    };
                    if let Some(v) = direct {
                        return v;
                    }
                }
            }
        }
        let v = self.eval_cc(cc);
        self.b.ins().icmp_imm(IntCC::NotEqual, v, 0)
    }

    /// Evaluate an x86 condition code (0..15) returning `I32` (0 or 1).
    fn eval_cc(&mut self, cc: u8) -> Value {
        match cc {
            0 => self.b.use_var(self.of), // O
            1 => {
                let v = self.b.use_var(self.of);
                self.b.ins().bxor_imm(v, 1)
            } // NO
            2 => self.b.use_var(self.cf), // B/C/NAE
            3 => {
                let v = self.b.use_var(self.cf);
                self.b.ins().bxor_imm(v, 1)
            } // NB/AE/NC
            4 => self.b.use_var(self.zf), // E/Z
            5 => {
                let v = self.b.use_var(self.zf);
                self.b.ins().bxor_imm(v, 1)
            } // NE/NZ
            6 => {
                let c = self.b.use_var(self.cf);
                let z = self.b.use_var(self.zf);
                self.b.ins().bor(c, z)
            } // BE/NA
            7 => {
                let c = self.b.use_var(self.cf);
                let z = self.b.use_var(self.zf);
                let cz = self.b.ins().bor(c, z);
                self.b.ins().bxor_imm(cz, 1)
            } // A/NBE
            8 => self.b.use_var(self.sf), // S
            9 => {
                let v = self.b.use_var(self.sf);
                self.b.ins().bxor_imm(v, 1)
            } // NS
            10 => self.b.use_var(self.pf), // P/PE
            11 => {
                let v = self.b.use_var(self.pf);
                self.b.ins().bxor_imm(v, 1)
            } // NP/PO
            12 => {
                let s = self.b.use_var(self.sf);
                let o = self.b.use_var(self.of);
                self.b.ins().bxor(s, o)
            } // L/NGE
            13 => {
                let s = self.b.use_var(self.sf);
                let o = self.b.use_var(self.of);
                let x = self.b.ins().bxor(s, o);
                self.b.ins().bxor_imm(x, 1)
            } // GE/NL
            14 => {
                let s = self.b.use_var(self.sf);
                let o = self.b.use_var(self.of);
                let z = self.b.use_var(self.zf);
                let x = self.b.ins().bxor(s, o);
                self.b.ins().bor(x, z)
            } // LE/NG
            _ => {
                let s = self.b.use_var(self.sf);
                let o = self.b.use_var(self.of);
                let z = self.b.use_var(self.zf);
                let x = self.b.ins().bxor(s, o);
                let xz = self.b.ins().bor(x, z);
                self.b.ins().bxor_imm(xz, 1)
            } // G/NLE
        }
    }

    fn mnemonic_cc(m: Mnemonic) -> Option<u8> {
        Some(match m {
            Mnemonic::Jo | Mnemonic::Seto | Mnemonic::Cmovo => 0,
            Mnemonic::Jno | Mnemonic::Setno | Mnemonic::Cmovno => 1,
            Mnemonic::Jb | Mnemonic::Setb | Mnemonic::Cmovb => 2,
            Mnemonic::Jae | Mnemonic::Setae | Mnemonic::Cmovae => 3,
            Mnemonic::Je | Mnemonic::Sete | Mnemonic::Cmove => 4,
            Mnemonic::Jne | Mnemonic::Setne | Mnemonic::Cmovne => 5,
            Mnemonic::Jbe | Mnemonic::Setbe | Mnemonic::Cmovbe => 6,
            Mnemonic::Ja | Mnemonic::Seta | Mnemonic::Cmova => 7,
            Mnemonic::Js | Mnemonic::Sets | Mnemonic::Cmovs => 8,
            Mnemonic::Jns | Mnemonic::Setns | Mnemonic::Cmovns => 9,
            Mnemonic::Jp | Mnemonic::Setp | Mnemonic::Cmovp => 10,
            Mnemonic::Jnp | Mnemonic::Setnp | Mnemonic::Cmovnp => 11,
            Mnemonic::Jl | Mnemonic::Setl | Mnemonic::Cmovl => 12,
            Mnemonic::Jge | Mnemonic::Setge | Mnemonic::Cmovge => 13,
            Mnemonic::Jle | Mnemonic::Setle | Mnemonic::Cmovle => 14,
            Mnemonic::Jg | Mnemonic::Setg | Mnemonic::Cmovg => 15,
            _ => return None,
        })
    }

    fn emit_tail(&mut self, target_va: Value) {
        self.flush_state_to_cpu(true);
        self.b.ins().return_(&[target_va]);
    }

    fn emit_backedge_yield(&mut self) {
        // Poll the cooperative scheduler every 128 backward branches. Bink's
        // video/audio worker threads share the guest machine lock with the
        // render thread; 1,024 branches still allowed long decode/render loops
        // to delay DirectSound writes by hundreds of milliseconds. The hook
        // is an atomic no-op when nobody is waiting, and only hands over when
        // the high-priority audio worker is actually queued.
        let cnt = self.b.ins().load(types::I32, mf_trusted(), self.cpu, 72); // c_backedges
        let ncnt = self.b.ins().iadd_imm(cnt, 1);
        self.b.ins().store(mf_trusted(), ncnt, self.cpu, 72);
        let masked = self.b.ins().band_imm(ncnt, 0x7F);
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
        let m = ins.mnemonic();
        let pc = ins.ip() as u32;
        let next_pc = ins.next_ip() as u32;

        // Invalidate cached direct comparison before any instruction that touches arithmetic flags.
        if (ins.rflags_modified() & ALL_ARITH_FLAGS) != 0
            || matches!(
                m,
                Mnemonic::Call
                    | Mnemonic::Cpuid
                    | Mnemonic::Sahf
                    | Mnemonic::Popf
                    | Mnemonic::Popfd
                    | Mnemonic::Int
                    | Mnemonic::Int3
                    | Mnemonic::Into
                    | Mnemonic::Fcomi
                    | Mnemonic::Fucomi
                    | Mnemonic::Fcomip
                    | Mnemonic::Fucomip
                    | Mnemonic::Comiss
                    | Mnemonic::Ucomiss
                    | Mnemonic::Comisd
                    | Mnemonic::Ucomisd
            )
        {
            self.last_cmp = None;
        }

        // First check FP/SIMD (x87, MMX, SSE/SSE2).
        if self.try_lower_fp_simd(ins)? {
            return Ok(false);
        }

        match m {
            // ---------------- NOPs & Fences ----------------
            Mnemonic::Pause => {
                // Cooperative yield on x86 spin-wait PAUSE so busy-waiting threads
                // immediately hand off the global machine lock to queued waiters (#13, #14).
                let gv = self.helper_gv(HelperId::YieldCheck);
                let fptr = self.b.ins().symbol_value(types::I64, gv);
                self.b.ins().call_indirect(self.sig_cpu_only, fptr, &[self.cpu]);
                Ok(false)
            }
            Mnemonic::Nop
            | Mnemonic::Prefetch
            | Mnemonic::Prefetchw
            | Mnemonic::Prefetcht0
            | Mnemonic::Prefetcht1
            | Mnemonic::Prefetcht2
            | Mnemonic::Prefetchnta
            | Mnemonic::Lfence
            | Mnemonic::Mfence
            | Mnemonic::Sfence
            | Mnemonic::Clflush => Ok(false),

            // ---------------- Data Movement ----------------
            Mnemonic::Mov => {
                let sz = self.op_size(ins, 0);
                let v = self.read_op_sized(ins, 1, sz);
                self.write_op_sized(ins, 0, v, sz);
                Ok(false)
            }
            Mnemonic::Movzx => {
                let dst_sz = self.op_size(ins, 0);
                let src_sz = self.op_size(ins, 1);
                let v = self.read_op_sized(ins, 1, src_sz);
                let mv = self.mask_val(v, src_sz);
                self.write_op_sized(ins, 0, mv, dst_sz);
                Ok(false)
            }
            Mnemonic::Movsx => {
                let dst_sz = self.op_size(ins, 0);
                let src_sz = self.op_size(ins, 1);
                let v = self.read_op_sized(ins, 1, src_sz);
                let sv = self.sign_extend_to_32(v, src_sz);
                self.write_op_sized(ins, 0, sv, dst_sz);
                Ok(false)
            }
            Mnemonic::Lea => {
                let dst_sz = self.op_size(ins, 0);
                let ea = self.compute_offset32(ins);
                self.write_op_sized(ins, 0, ea, dst_sz);
                Ok(false)
            }
            Mnemonic::Xchg => {
                let sz = self.op_size(ins, 0);
                let a = self.read_op_sized(ins, 0, sz);
                let b = self.read_op_sized(ins, 1, sz);
                self.write_op_sized(ins, 0, b, sz);
                self.write_op_sized(ins, 1, a, sz);
                Ok(false)
            }
            Mnemonic::Bswap => {
                let v = self.read_op32(ins, 0);
                let r = self.b.ins().bswap(v);
                self.write_op32(ins, 0, r);
                Ok(false)
            }
            Mnemonic::Xlatb => {
                let ebx = self.read_gpr32(3);
                let al = self.read_reg(Register::AL);
                let ea = self.b.ins().iadd(ebx, al);
                let ptr = self.guest_to_host(ea);
                let v = self.b.ins().uload8(types::I32, mf_xmm(), ptr, 0);
                self.write_reg(Register::AL, v);
                Ok(false)
            }

            // ---------------- Stack ----------------
            Mnemonic::Push => {
                let sz = self.op_size(ins, 0);
                if sz == 2 {
                    let v = self.read_op_sized(ins, 0, 2);
                    self.push16(v);
                } else {
                    let v = if matches!(ins.op0_kind(), OpKind::Immediate8to32) {
                        self.b.ins().iconst(types::I32, ins.immediate8to32() as u32 as i64)
                    } else if matches!(ins.op0_kind(), OpKind::Immediate8) {
                        self.b.ins().iconst(types::I32, (ins.immediate8() as i8 as i32 as u32) as i64)
                    } else {
                        self.read_op_sized(ins, 0, 4)
                    };
                    self.push32(v);
                }
                Ok(false)
            }
            Mnemonic::Pop => {
                let sz = self.op_size(ins, 0);
                if sz == 2 {
                    let v = self.pop16();
                    self.write_op_sized(ins, 0, v, 2);
                } else {
                    // Pop increments ESP BEFORE evaluating memory operand `[esp + disp]` (x86 spec!).
                    let v = self.pop32();
                    self.write_op_sized(ins, 0, v, 4);
                }
                Ok(false)
            }
            Mnemonic::Pushad | Mnemonic::Pusha => {
                let esp0 = self.read_gpr32(4);
                for r in [0usize, 1, 2, 3] {
                    let v = self.read_gpr32(r);
                    self.push32(v);
                }
                self.push32(esp0);
                for r in [5usize, 6, 7] {
                    let v = self.read_gpr32(r);
                    self.push32(v);
                }
                Ok(false)
            }
            Mnemonic::Popad | Mnemonic::Popa => {
                for r in [7usize, 6, 5] {
                    let v = self.pop32();
                    self.write_gpr32(r, v);
                }
                let _skip_esp = self.pop32();
                for r in [3usize, 2, 1, 0] {
                    let v = self.pop32();
                    self.write_gpr32(r, v);
                }
                Ok(false)
            }
            Mnemonic::Pushfd | Mnemonic::Pushf => {
                self.flush_eflags_to_cpu();
                let fl = self.b.ins().load(types::I32, mf_trusted(), self.cpu, OFF_EFLAGS);
                let fl = self.b.ins().bor_imm(fl, 0x202); // reserved bit 1 + IF
                if m == Mnemonic::Pushf {
                    self.push16(fl);
                } else {
                    self.push32(fl);
                }
                Ok(false)
            }
            Mnemonic::Popfd | Mnemonic::Popf => {
                let fl = if m == Mnemonic::Popf { self.pop16() } else { self.pop32() };
                self.b.ins().store(mf_trusted(), fl, self.cpu, OFF_EFLAGS);
                self.reload_eflags_from_cpu();
                Ok(false)
            }
            Mnemonic::Leave => {
                let ebp = self.read_gpr32(5);
                self.write_gpr32(4, ebp);
                let old_ebp = self.pop32();
                self.write_gpr32(5, old_ebp);
                Ok(false)
            }
            Mnemonic::Enter => {
                let alloc = ins.immediate16() as i64;
                let old_ebp = self.read_gpr32(5);
                self.push32(old_ebp);
                let esp = self.read_gpr32(4);
                self.write_gpr32(5, esp);
                if alloc != 0 {
                    let nesp = self.b.ins().iadd_imm(esp, -alloc);
                    self.write_gpr32(4, nesp);
                }
                Ok(false)
            }

            // ---------------- Integer Arithmetic ----------------
            Mnemonic::Add => {
                let sz = self.op_size(ins, 0);
                let a = self.read_op_sized(ins, 0, sz);
                let b = self.read_op_sized(ins, 1, sz);
                let r = self.b.ins().iadd(a, b);
                self.write_op_sized(ins, 0, r, sz);
                self.set_add_flags(a, b, r, None, sz, true);
                Ok(false)
            }
            Mnemonic::Adc => {
                let sz = self.op_size(ins, 0);
                let a = self.read_op_sized(ins, 0, sz);
                let b = self.read_op_sized(ins, 1, sz);
                let cf = self.b.use_var(self.cf);
                let s = self.b.ins().iadd(a, b);
                let r = self.b.ins().iadd(s, cf);
                self.write_op_sized(ins, 0, r, sz);
                self.set_add_flags(a, b, r, Some(cf), sz, true);
                Ok(false)
            }
            Mnemonic::Sub => {
                let sz = self.op_size(ins, 0);
                let a = self.read_op_sized(ins, 0, sz);
                let b = self.read_op_sized(ins, 1, sz);
                let r = self.b.ins().isub(a, b);
                self.write_op_sized(ins, 0, r, sz);
                self.set_sub_flags(a, b, r, None, sz, true);
                let ma = self.mask_val(a, sz);
                let mb = self.mask_val(b, sz);
                self.last_cmp = Some(LastCmp::Sub { a: ma, b: mb, size: sz });
                Ok(false)
            }
            Mnemonic::Sbb => {
                let sz = self.op_size(ins, 0);
                let a = self.read_op_sized(ins, 0, sz);
                let b = self.read_op_sized(ins, 1, sz);
                let cf = self.b.use_var(self.cf);
                let d = self.b.ins().isub(a, b);
                let r = self.b.ins().isub(d, cf);
                self.write_op_sized(ins, 0, r, sz);
                self.set_sub_flags(a, b, r, Some(cf), sz, true);
                Ok(false)
            }
            Mnemonic::Cmp => {
                let sz = self.op_size(ins, 0);
                let a = self.read_op_sized(ins, 0, sz);
                let b = self.read_op_sized(ins, 1, sz);
                let r = self.b.ins().isub(a, b);
                self.set_sub_flags(a, b, r, None, sz, true);
                let ma = self.mask_val(a, sz);
                let mb = self.mask_val(b, sz);
                self.last_cmp = Some(LastCmp::Sub { a: ma, b: mb, size: sz });
                Ok(false)
            }
            Mnemonic::Inc => {
                let sz = self.op_size(ins, 0);
                let a = self.read_op_sized(ins, 0, sz);
                let one = self.b.ins().iconst(types::I32, 1);
                let r = self.b.ins().iadd(a, one);
                self.write_op_sized(ins, 0, r, sz);
                self.set_add_flags(a, one, r, None, sz, false); // INC preserves CF
                Ok(false)
            }
            Mnemonic::Dec => {
                let sz = self.op_size(ins, 0);
                let a = self.read_op_sized(ins, 0, sz);
                let one = self.b.ins().iconst(types::I32, 1);
                let r = self.b.ins().isub(a, one);
                self.write_op_sized(ins, 0, r, sz);
                self.set_sub_flags(a, one, r, None, sz, false); // DEC preserves CF
                Ok(false)
            }
            Mnemonic::Neg => {
                let sz = self.op_size(ins, 0);
                let a = self.read_op_sized(ins, 0, sz);
                let zero = self.b.ins().iconst(types::I32, 0);
                let r = self.b.ins().isub(zero, a);
                self.write_op_sized(ins, 0, r, sz);
                self.set_sub_flags(zero, a, r, None, sz, true);
                Ok(false)
            }
            Mnemonic::Not => {
                let sz = self.op_size(ins, 0);
                let a = self.read_op_sized(ins, 0, sz);
                let r = self.b.ins().bnot(a);
                self.write_op_sized(ins, 0, r, sz);
                Ok(false)
            }

            // ---------------- Bitwise Logic ----------------
            Mnemonic::And => {
                let sz = self.op_size(ins, 0);
                let a = self.read_op_sized(ins, 0, sz);
                let b = self.read_op_sized(ins, 1, sz);
                let r = self.b.ins().band(a, b);
                self.write_op_sized(ins, 0, r, sz);
                self.set_logic_flags(r, sz);
                let mr = self.mask_val(r, sz);
                self.last_cmp = Some(LastCmp::Logic { res: mr, size: sz });
                Ok(false)
            }
            Mnemonic::Or => {
                let sz = self.op_size(ins, 0);
                let a = self.read_op_sized(ins, 0, sz);
                let b = self.read_op_sized(ins, 1, sz);
                let r = self.b.ins().bor(a, b);
                self.write_op_sized(ins, 0, r, sz);
                self.set_logic_flags(r, sz);
                let mr = self.mask_val(r, sz);
                self.last_cmp = Some(LastCmp::Logic { res: mr, size: sz });
                Ok(false)
            }
            Mnemonic::Xor => {
                let sz = self.op_size(ins, 0);
                let r = if ins.op0_kind() == OpKind::Register
                    && ins.op1_kind() == OpKind::Register
                    && ins.op0_register() == ins.op1_register()
                {
                    let z = self.b.ins().iconst(types::I32, 0);
                    self.write_op_sized(ins, 0, z, sz);
                    z
                } else {
                    let a = self.read_op_sized(ins, 0, sz);
                    let b = self.read_op_sized(ins, 1, sz);
                    let r = self.b.ins().bxor(a, b);
                    self.write_op_sized(ins, 0, r, sz);
                    r
                };
                self.set_logic_flags(r, sz);
                let mr = self.mask_val(r, sz);
                self.last_cmp = Some(LastCmp::Logic { res: mr, size: sz });
                Ok(false)
            }
            Mnemonic::Test => {
                let sz = self.op_size(ins, 0);
                let a = self.read_op_sized(ins, 0, sz);
                let b = self.read_op_sized(ins, 1, sz);
                let r = self.b.ins().band(a, b);
                self.set_logic_flags(r, sz);
                let mr = self.mask_val(r, sz);
                self.last_cmp = Some(LastCmp::Logic { res: mr, size: sz });
                Ok(false)
            }

            // ---------------- Multiply & Divide ----------------
            Mnemonic::Mul => {
                let sz = self.op_size(ins, 0);
                let rhs = self.read_op_sized(ins, 0, sz);
                let eax = self.read_gpr32(0);
                let edx = self.read_gpr32(2);
                self.b.ins().store(mf_trusted(), eax, self.cpu, GPR_OFFSETS[0]);
                self.b.ins().store(mf_trusted(), edx, self.cpu, GPR_OFFSETS[2]);
                let szv = self.b.ins().iconst(types::I32, sz as i64);
                let sgn = self.b.ins().iconst(types::I32, 0);
                let gv = self.helper_gv(HelperId::MulExt);
                let fptr = self.b.ins().symbol_value(types::I64, gv);
                let call = self.b.ins().call_indirect(self.sig_mul_ext, fptr, &[self.cpu, rhs, szv, sgn]);
                let ov = self.b.inst_results(call)[0];
                let neax = self.b.ins().load(types::I32, mf_trusted(), self.cpu, GPR_OFFSETS[0]);
                let nedx = self.b.ins().load(types::I32, mf_trusted(), self.cpu, GPR_OFFSETS[2]);
                self.write_gpr32(0, neax);
                self.write_gpr32(2, nedx);
                self.b.def_var(self.cf, ov);
                self.b.def_var(self.of, ov);
                Ok(false)
            }
            Mnemonic::Imul => {
                if ins.op_count() == 1 {
                    let sz = self.op_size(ins, 0);
                    let rhs = self.read_op_sized(ins, 0, sz);
                    let eax = self.read_gpr32(0);
                    let edx = self.read_gpr32(2);
                    self.b.ins().store(mf_trusted(), eax, self.cpu, GPR_OFFSETS[0]);
                    self.b.ins().store(mf_trusted(), edx, self.cpu, GPR_OFFSETS[2]);
                    let szv = self.b.ins().iconst(types::I32, sz as i64);
                    let sgn = self.b.ins().iconst(types::I32, 1);
                    let gv = self.helper_gv(HelperId::MulExt);
                    let fptr = self.b.ins().symbol_value(types::I64, gv);
                    let call = self.b.ins().call_indirect(self.sig_mul_ext, fptr, &[self.cpu, rhs, szv, sgn]);
                    let ov = self.b.inst_results(call)[0];
                    let neax = self.b.ins().load(types::I32, mf_trusted(), self.cpu, GPR_OFFSETS[0]);
                    let nedx = self.b.ins().load(types::I32, mf_trusted(), self.cpu, GPR_OFFSETS[2]);
                    self.write_gpr32(0, neax);
                    self.write_gpr32(2, nedx);
                    self.b.def_var(self.cf, ov);
                    self.b.def_var(self.of, ov);
                } else {
                    let sz = self.op_size(ins, 0);
                    let (a_op, b_op) = if ins.op_count() == 2 { (0, 1) } else { (1, 2) };
                    let a = self.read_op_sized(ins, a_op, sz);
                    let b = self.read_op_sized(ins, b_op, sz);
                    let sa = self.sign_extend_to_32(a, sz);
                    let sb = self.sign_extend_to_32(b, sz);
                    let a64 = self.b.ins().sextend(types::I64, sa);
                    let b64 = self.b.ins().sextend(types::I64, sb);
                    let p64 = self.b.ins().imul(a64, b64);
                    let p32 = self.b.ins().ireduce(types::I32, p64);
                    self.write_op_sized(ins, 0, p32, sz);
                    if (self.cur_live_flags & (RflagsBits::CF | RflagsBits::OF)) != 0 {
                        let trunc_s = self.sign_extend_to_32(p32, sz);
                        let trunc64 = self.b.ins().sextend(types::I64, trunc_s);
                        let ov_b = self.b.ins().icmp(IntCC::NotEqual, p64, trunc64);
                        let ov = self.b.ins().uextend(types::I32, ov_b);
                        self.b.def_var(self.cf, ov);
                        self.b.def_var(self.of, ov);
                    }
                }
                Ok(false)
            }
            Mnemonic::Div | Mnemonic::Idiv => {
                let sz = self.op_size(ins, 0);
                let div = self.read_op_sized(ins, 0, sz);
                let eax = self.read_gpr32(0);
                let edx = self.read_gpr32(2);
                self.b.ins().store(mf_trusted(), eax, self.cpu, GPR_OFFSETS[0]);
                self.b.ins().store(mf_trusted(), edx, self.cpu, GPR_OFFSETS[2]);
                let szv = self.b.ins().iconst(types::I32, sz as i64);
                let sgn = self.b.ins().iconst(types::I32, if m == Mnemonic::Idiv { 1 } else { 0 });
                let gv = self.helper_gv(HelperId::Div32);
                let fptr = self.b.ins().symbol_value(types::I64, gv);
                self.b.ins().call_indirect(self.sig_div32, fptr, &[self.cpu, div, szv, sgn]);
                let neax = self.b.ins().load(types::I32, mf_trusted(), self.cpu, GPR_OFFSETS[0]);
                let nedx = self.b.ins().load(types::I32, mf_trusted(), self.cpu, GPR_OFFSETS[2]);
                self.write_gpr32(0, neax);
                self.write_gpr32(2, nedx);
                Ok(false)
            }

            // ---------------- Sign Extensions ----------------
            Mnemonic::Cbw => {
                let al = self.read_reg(Register::AL);
                let s = self.sign_extend_to_32(al, 1);
                self.write_reg(Register::AX, s);
                Ok(false)
            }
            Mnemonic::Cwde => {
                let ax = self.read_reg(Register::AX);
                let s = self.sign_extend_to_32(ax, 2);
                self.write_gpr32(0, s);
                Ok(false)
            }
            Mnemonic::Cwd => {
                let ax = self.read_reg(Register::AX);
                let s = self.sign_extend_to_32(ax, 2);
                let hi = self.b.ins().sshr_imm(s, 31);
                self.write_reg(Register::DX, hi);
                Ok(false)
            }
            Mnemonic::Cdq => {
                let eax = self.read_gpr32(0);
                let edx = self.b.ins().sshr_imm(eax, 31);
                self.write_gpr32(2, edx);
                Ok(false)
            }

            // ---------------- Shifts & Rotates ----------------
            Mnemonic::Shl | Mnemonic::Sal | Mnemonic::Shr | Mnemonic::Sar => {
                self.lower_shift(ins, m);
                Ok(false)
            }
            Mnemonic::Rol | Mnemonic::Ror | Mnemonic::Rcl | Mnemonic::Rcr => {
                self.lower_rotate(ins, m);
                Ok(false)
            }
            Mnemonic::Shld | Mnemonic::Shrd => {
                self.lower_double_shift(ins, m == Mnemonic::Shld);
                Ok(false)
            }

            // ---------------- Bit Test & Scan ----------------
            Mnemonic::Bt | Mnemonic::Bts | Mnemonic::Btr | Mnemonic::Btc => {
                self.lower_bit_test(ins, m);
                Ok(false)
            }
            Mnemonic::Bsf | Mnemonic::Bsr => {
                let sz = self.op_size(ins, 0);
                let src = self.read_op_sized(ins, 1, sz);
                let ms = self.mask_val(src, sz);
                let is_zero = self.b.ins().icmp_imm(IntCC::Equal, ms, 0);
                let zf = self.b.ins().uextend(types::I32, is_zero);
                self.b.def_var(self.zf, zf);
                let idx = if m == Mnemonic::Bsf {
                    self.b.ins().ctz(ms)
                } else {
                    let lz = self.b.ins().clz(ms);
                    let c31 = self.b.ins().iconst(types::I32, 31);
                    self.b.ins().isub(c31, lz)
                };
                let old_dst = self.read_op_sized(ins, 0, sz);
                let res = self.b.ins().select(is_zero, old_dst, idx);
                self.write_op_sized(ins, 0, res, sz);
                Ok(false)
            }

            // ---------------- SETcc & CMOVcc ----------------
            Mnemonic::Seto | Mnemonic::Setno | Mnemonic::Setb | Mnemonic::Setae | Mnemonic::Sete
            | Mnemonic::Setne | Mnemonic::Setbe | Mnemonic::Seta | Mnemonic::Sets | Mnemonic::Setns
            | Mnemonic::Setp | Mnemonic::Setnp | Mnemonic::Setl | Mnemonic::Setge | Mnemonic::Setle
            | Mnemonic::Setg => {
                let cc = Self::mnemonic_cc(m).unwrap();
                let b = self.eval_cc_bool(cc);
                let v = self.b.ins().uextend(types::I32, b);
                self.write_op_sized(ins, 0, v, 1);
                Ok(false)
            }
            Mnemonic::Cmovo | Mnemonic::Cmovno | Mnemonic::Cmovb | Mnemonic::Cmovae | Mnemonic::Cmove
            | Mnemonic::Cmovne | Mnemonic::Cmovbe | Mnemonic::Cmova | Mnemonic::Cmovs | Mnemonic::Cmovns
            | Mnemonic::Cmovp | Mnemonic::Cmovnp | Mnemonic::Cmovl | Mnemonic::Cmovge | Mnemonic::Cmovle
            | Mnemonic::Cmovg => {
                let cc = Self::mnemonic_cc(m).unwrap();
                let cond = self.eval_cc_bool(cc);
                let sz = self.op_size(ins, 0);
                let old = self.read_op_sized(ins, 0, sz);
                let src = self.read_op_sized(ins, 1, sz);
                let res = self.b.ins().select(cond, src, old);
                self.write_op_sized(ins, 0, res, sz);
                Ok(false)
            }

            // ---------------- Flag Ops ----------------
            Mnemonic::Clc => {
                let z = self.b.ins().iconst(types::I32, 0);
                self.b.def_var(self.cf, z);
                Ok(false)
            }
            Mnemonic::Stc => {
                let one = self.b.ins().iconst(types::I32, 1);
                self.b.def_var(self.cf, one);
                Ok(false)
            }
            Mnemonic::Cmc => {
                let c = self.b.use_var(self.cf);
                let nc = self.b.ins().bxor_imm(c, 1);
                self.b.def_var(self.cf, nc);
                Ok(false)
            }
            Mnemonic::Cld => {
                let z = self.b.ins().iconst(types::I32, 0);
                self.b.def_var(self.df, z);
                Ok(false)
            }
            Mnemonic::Std => {
                let one = self.b.ins().iconst(types::I32, 1);
                self.b.def_var(self.df, one);
                Ok(false)
            }
            Mnemonic::Lahf => {
                let cf = self.b.use_var(self.cf);
                let pf = self.b.use_var(self.pf);
                let af = self.b.use_var(self.af);
                let zf = self.b.use_var(self.zf);
                let sf = self.b.use_var(self.sf);
                let mut ah = self.b.ins().bor_imm(cf, 0x02);
                let t = self.b.ins().ishl_imm(pf, 2); ah = self.b.ins().bor(ah, t);
                let t = self.b.ins().ishl_imm(af, 4); ah = self.b.ins().bor(ah, t);
                let t = self.b.ins().ishl_imm(zf, 6); ah = self.b.ins().bor(ah, t);
                let t = self.b.ins().ishl_imm(sf, 7); ah = self.b.ins().bor(ah, t);
                self.write_reg(Register::AH, ah);
                Ok(false)
            }
            Mnemonic::Sahf => {
                let ah = self.read_reg(Register::AH);
                let cf = self.b.ins().band_imm(ah, 1);
                let pf = self.b.ins().ushr_imm(ah, 2); let pf = self.b.ins().band_imm(pf, 1);
                let af = self.b.ins().ushr_imm(ah, 4); let af = self.b.ins().band_imm(af, 1);
                let zf = self.b.ins().ushr_imm(ah, 6); let zf = self.b.ins().band_imm(zf, 1);
                let sf = self.b.ins().ushr_imm(ah, 7); let sf = self.b.ins().band_imm(sf, 1);
                self.b.def_var(self.cf, cf);
                self.b.def_var(self.pf, pf);
                self.b.def_var(self.af, af);
                self.b.def_var(self.zf, zf);
                self.b.def_var(self.sf, sf);
                Ok(false)
            }
            Mnemonic::Salc => {
                let cf = self.b.use_var(self.cf);
                let v = self.b.ins().ineg(cf);
                self.write_reg(Register::AL, v);
                Ok(false)
            }

            // ---------------- String Operations ----------------
            Mnemonic::Movsb | Mnemonic::Movsw | Mnemonic::Movsd | Mnemonic::Stosb | Mnemonic::Stosw
            | Mnemonic::Stosd | Mnemonic::Lodsb | Mnemonic::Lodsw | Mnemonic::Lodsd | Mnemonic::Cmpsb
            | Mnemonic::Cmpsw | Mnemonic::Cmpsd | Mnemonic::Scasb | Mnemonic::Scasw | Mnemonic::Scasd => {
                let (op, esz) = match m {
                    Mnemonic::Movsb => (0u32, 1u32),
                    Mnemonic::Movsw => (0, 2),
                    Mnemonic::Movsd => (0, 4),
                    Mnemonic::Stosb => (1, 1),
                    Mnemonic::Stosw => (1, 2),
                    Mnemonic::Stosd => (1, 4),
                    Mnemonic::Lodsb => (2, 1),
                    Mnemonic::Lodsw => (2, 2),
                    Mnemonic::Lodsd => (2, 4),
                    Mnemonic::Cmpsb => (3, 1),
                    Mnemonic::Cmpsw => (3, 2),
                    Mnemonic::Cmpsd => (3, 4),
                    Mnemonic::Scasb => (4, 1),
                    Mnemonic::Scasw => (4, 2),
                    _ => (4, 4),
                };
                let rep = if ins.has_repne_prefix() {
                    2u32
                } else if ins.has_rep_prefix() || ins.has_repe_prefix() {
                    1u32
                } else {
                    0u32
                };
                self.flush_all_touched_to_cpu();
                let opv = self.b.ins().iconst(types::I32, op as i64);
                let szv = self.b.ins().iconst(types::I32, esz as i64);
                let repv = self.b.ins().iconst(types::I32, rep as i64);
                let gv = self.helper_gv(HelperId::RepString);
                let fptr = self.b.ins().symbol_value(types::I64, gv);
                self.b.ins().call_indirect(self.sig_rep, fptr, &[self.cpu, self.mem_base, opv, szv, repv]);
                self.reload_all_touched_from_cpu();
                Ok(false)
            }

            // ---------------- Atomics ----------------
            Mnemonic::Cmpxchg => {
                let sz = self.op_size(ins, 0);
                let new_val = self.read_op_sized(ins, 1, sz);
                if ins.op0_kind() == OpKind::Memory {
                    let ea = self.compute_ea32(ins);
                    let eax = self.read_gpr32(0);
                    self.b.ins().store(mf_trusted(), eax, self.cpu, GPR_OFFSETS[0]);
                    self.flush_eflags_to_cpu();
                    let szv = self.b.ins().iconst(types::I32, sz as i64);
                    let gv = self.helper_gv(HelperId::LockCmpxchg);
                    let fptr = self.b.ins().symbol_value(types::I64, gv);
                    self.b.ins().call_indirect(self.sig_cmpxchg, fptr, &[self.cpu, self.mem_base, ea, new_val, szv]);
                    let neax = self.b.ins().load(types::I32, mf_trusted(), self.cpu, GPR_OFFSETS[0]);
                    self.write_gpr32(0, neax);
                    self.reload_eflags_from_cpu();
                } else {
                    let old = self.read_op_sized(ins, 0, sz);
                    let eax0 = self.read_gpr32(0);
                    let acc = self.mask_val(eax0, sz);
                    let mold = self.mask_val(old, sz);
                    let diff = self.b.ins().isub(acc, mold);
                    self.set_sub_flags(acc, mold, diff, None, sz, true);
                    let eq = self.b.ins().icmp(IntCC::Equal, acc, mold);
                    let dst_res = self.b.ins().select(eq, new_val, old);
                    self.write_op_sized(ins, 0, dst_res, sz);
                    let cur_eax = self.read_gpr32(0);
                    let acc_res = self.b.ins().select(eq, cur_eax, old);
                    match sz {
                        1 => self.write_reg(Register::AL, acc_res),
                        2 => self.write_reg(Register::AX, acc_res),
                        _ => self.write_gpr32(0, acc_res),
                    }
                }
                Ok(false)
            }
            Mnemonic::Cmpxchg8b => {
                let ea = self.compute_ea32(ins);
                self.flush_all_touched_to_cpu();
                let gv = self.helper_gv(HelperId::LockCmpxchg8b);
                let fptr = self.b.ins().symbol_value(types::I64, gv);
                self.b.ins().call_indirect(self.sig_cmpxchg8b, fptr, &[self.cpu, self.mem_base, ea]);
                self.reload_all_touched_from_cpu();
                Ok(false)
            }
            Mnemonic::Xadd => {
                let sz = self.op_size(ins, 0);
                let src = self.read_op_sized(ins, 1, sz);
                if ins.op0_kind() == OpKind::Memory {
                    let ea = self.compute_ea32(ins);
                    self.flush_eflags_to_cpu();
                    let szv = self.b.ins().iconst(types::I32, sz as i64);
                    let gv = self.helper_gv(HelperId::LockXadd);
                    let fptr = self.b.ins().symbol_value(types::I64, gv);
                    let call = self.b.ins().call_indirect(self.sig_xadd, fptr, &[self.cpu, self.mem_base, ea, src, szv]);
                    let old = self.b.inst_results(call)[0];
                    self.write_op_sized(ins, 1, old, sz);
                    self.reload_eflags_from_cpu();
                } else {
                    let old = self.read_op_sized(ins, 0, sz);
                    let sum = self.b.ins().iadd(old, src);
                    self.write_op_sized(ins, 0, sum, sz);
                    self.write_op_sized(ins, 1, old, sz);
                    self.set_add_flags(old, src, sum, None, sz, true);
                }
                Ok(false)
            }

            // ---------------- CPUID / RDTSC ----------------
            Mnemonic::Cpuid => {
                self.flush_all_touched_to_cpu();
                let gv = self.helper_gv(HelperId::Cpuid);
                let fptr = self.b.ins().symbol_value(types::I64, gv);
                self.b.ins().call_indirect(self.sig_cpu_only, fptr, &[self.cpu]);
                self.reload_all_touched_from_cpu();
                Ok(false)
            }
            Mnemonic::Rdtsc | Mnemonic::Rdtscp => {
                let gv = self.helper_gv(HelperId::Rdtsc);
                let fptr = self.b.ins().symbol_value(types::I64, gv);
                self.b.ins().call_indirect(self.sig_cpu_only, fptr, &[self.cpu]);
                let lo = self.b.ins().load(types::I32, mf_trusted(), self.cpu, GPR_OFFSETS[0]);
                let hi = self.b.ins().load(types::I32, mf_trusted(), self.cpu, GPR_OFFSETS[2]);
                self.write_gpr32(0, lo);
                self.write_gpr32(2, hi);
                Ok(false)
            }

            // ---------------- Control Flow ----------------
            Mnemonic::Jmp => {
                if ins.op_count() == 1
                    && matches!(ins.op0_kind(), OpKind::NearBranch32 | OpKind::NearBranch16)
                {
                    let target = ins.near_branch_target() as u32;
                    if let Some(&blk) = self.blocks.get(&target) {
                        if target <= pc {
                            self.emit_backedge_yield();
                        }
                        self.b.ins().jump(blk, &[]);
                        return Ok(true);
                    }
                    let tv = self.b.ins().iconst(types::I32, target as i64);
                    self.emit_tail(tv);
                    return Ok(true);
                }
                let tv = self.read_op32(ins, 0);
                self.emit_tail(tv);
                Ok(true)
            }
            Mnemonic::Jo | Mnemonic::Jno | Mnemonic::Jb | Mnemonic::Jae | Mnemonic::Je
            | Mnemonic::Jne | Mnemonic::Jbe | Mnemonic::Ja | Mnemonic::Js | Mnemonic::Jns
            | Mnemonic::Jp | Mnemonic::Jnp | Mnemonic::Jl | Mnemonic::Jge | Mnemonic::Jle
            | Mnemonic::Jg => {
                let cc = Self::mnemonic_cc(m).unwrap();
                let cond = self.eval_cc_bool(cc);
                let target = ins.near_branch_target() as u32;
                let taken_blk = if let Some(&b) = self.blocks.get(&target) {
                    if target <= pc {
                        let yield_blk = self.b.create_block();
                        let not_taken_blk = self.blocks.get(&next_pc).copied();
                        let fall_blk = not_taken_blk.unwrap_or_else(|| self.b.create_block());
                        self.b.ins().brif(cond, yield_blk, &[], fall_blk, &[]);
                        self.b.switch_to_block(yield_blk);
                        self.b.seal_block(yield_blk);
                        self.emit_backedge_yield();
                        self.b.ins().jump(b, &[]);
                        if not_taken_blk.is_none() {
                            self.b.switch_to_block(fall_blk);
                            self.b.seal_block(fall_blk);
                            let nv = self.b.ins().iconst(types::I32, next_pc as i64);
                            self.emit_tail(nv);
                        }
                        return Ok(true);
                    }
                    Some(b)
                } else {
                    None
                };

                let fall_blk = self.blocks.get(&next_pc).copied();
                match (taken_blk, fall_blk) {
                    (Some(tb), Some(fb)) => {
                        self.b.ins().brif(cond, tb, &[], fb, &[]);
                    }
                    (Some(tb), None) => {
                        let fb = self.b.create_block();
                        self.b.ins().brif(cond, tb, &[], fb, &[]);
                        self.b.switch_to_block(fb);
                        self.b.seal_block(fb);
                        let nv = self.b.ins().iconst(types::I32, next_pc as i64);
                        self.emit_tail(nv);
                    }
                    (None, Some(fb)) => {
                        let tb = self.b.create_block();
                        self.b.ins().brif(cond, tb, &[], fb, &[]);
                        self.b.switch_to_block(tb);
                        self.b.seal_block(tb);
                        let tv = self.b.ins().iconst(types::I32, target as i64);
                        self.emit_tail(tv);
                    }
                    (None, None) => {
                        let tv = self.b.ins().iconst(types::I32, target as i64);
                        let nv = self.b.ins().iconst(types::I32, next_pc as i64);
                        let sel = self.b.ins().select(cond, tv, nv);
                        self.emit_tail(sel);
                    }
                }
                Ok(true)
            }
            Mnemonic::Jecxz | Mnemonic::Jcxz => {
                let ecx = if m == Mnemonic::Jcxz {
                    self.read_reg(Register::CX)
                } else {
                    self.read_gpr32(1)
                };
                let is_z = self.b.ins().icmp_imm(IntCC::Equal, ecx, 0);
                let target = ins.near_branch_target() as u32;
                let tb = self.blocks.get(&target).copied();
                let fb = self.blocks.get(&next_pc).copied();
                let t_blk = tb.unwrap_or_else(|| self.b.create_block());
                let f_blk = fb.unwrap_or_else(|| self.b.create_block());
                self.b.ins().brif(is_z, t_blk, &[], f_blk, &[]);
                if tb.is_none() {
                    self.b.switch_to_block(t_blk);
                    self.b.seal_block(t_blk);
                    let tv = self.b.ins().iconst(types::I32, target as i64);
                    self.emit_tail(tv);
                }
                if fb.is_none() {
                    self.b.switch_to_block(f_blk);
                    self.b.seal_block(f_blk);
                    let nv = self.b.ins().iconst(types::I32, next_pc as i64);
                    self.emit_tail(nv);
                }
                Ok(true)
            }
            Mnemonic::Loop | Mnemonic::Loope | Mnemonic::Loopne => {
                let ecx = self.read_gpr32(1);
                let necx = self.b.ins().iadd_imm(ecx, -1);
                self.write_gpr32(1, necx);
                let nz = self.b.ins().icmp_imm(IntCC::NotEqual, necx, 0);
                let take = match m {
                    Mnemonic::Loop => nz,
                    Mnemonic::Loope => {
                        let zf = self.b.use_var(self.zf);
                        let z1 = self.b.ins().icmp_imm(IntCC::NotEqual, zf, 0);
                        self.b.ins().band(nz, z1)
                    }
                    _ => {
                        let zf = self.b.use_var(self.zf);
                        let z0 = self.b.ins().icmp_imm(IntCC::Equal, zf, 0);
                        self.b.ins().band(nz, z0)
                    }
                };
                let target = ins.near_branch_target() as u32;
                let tb = self.blocks.get(&target).copied();
                let fb = self.blocks.get(&next_pc).copied();
                let t_blk = tb.unwrap_or_else(|| self.b.create_block());
                let f_blk = fb.unwrap_or_else(|| self.b.create_block());
                self.b.ins().brif(take, t_blk, &[], f_blk, &[]);
                if tb.is_none() {
                    self.b.switch_to_block(t_blk);
                    self.b.seal_block(t_blk);
                    let tv = self.b.ins().iconst(types::I32, target as i64);
                    self.emit_tail(tv);
                }
                if fb.is_none() {
                    self.b.switch_to_block(f_blk);
                    self.b.seal_block(f_blk);
                    let nv = self.b.ins().iconst(types::I32, next_pc as i64);
                    self.emit_tail(nv);
                }
                Ok(true)
            }
            Mnemonic::Call => {
                let ret_v = self.b.ins().iconst(types::I32, next_pc as i64);
                let (direct_target, target_v) =
                    if matches!(ins.op0_kind(), OpKind::NearBranch32 | OpKind::NearBranch16) {
                        let t = ins.near_branch_target() as u32;
                        // Special PIC idiom: `call $+5` simply pushes `next_pc` and falls through!
                        if t == next_pc {
                            self.push32(ret_v);
                            return Ok(false);
                        }
                        (Some(t), self.b.ins().iconst(types::I32, t as i64))
                    } else {
                        (None, self.read_op32(ins, 0))
                    };
                self.push32(ret_v);
                self.flush_all_touched_to_cpu();

                // Inline probe-0 fast path into `main_table.slots` (eliminates Rust `ac_jit_call`
                // trampoline, OnceLock, run_loop, and shared indirect-branch predictor contention
                // on ~98% of calls; misses/imports/EH/tail-calls fall back to `ac_jit_call`).
                let tbl_base = self.tbl_base.unwrap_or_else(|| {
                    let tbl_gv = self.helper_gv(HelperId::MainTableSlots);
                    self.b.ins().symbol_value(types::I64, tbl_gv)
                });
                let slot_ptr = if let Some(t) = direct_target {
                    let idx = ((t.wrapping_mul(0x9E37_79B1)) >> 14) as usize & crate::arena::CACHE_MASK;
                    let off_v = self.b.ins().iconst(types::I64, (idx * 16) as i64);
                    self.b.ins().iadd(tbl_base, off_v)
                } else {
                    let h = self.b.ins().imul_imm(target_v, 0x9E37_79B1u32 as i64);
                    let h = self.b.ins().ushr_imm(h, 14);
                    let h = self.b.ins().band_imm(h, crate::arena::CACHE_MASK as i64);
                    let h64 = self.b.ins().uextend(types::I64, h);
                    let off = self.b.ins().ishl_imm(h64, 4);
                    self.b.ins().iadd(tbl_base, off)
                };

                let slot_va = self.b.ins().load(types::I32, mf_trusted(), slot_ptr, 0);
                let va_ok = self.b.ins().icmp(IntCC::Equal, slot_va, target_v);
                let check_fn_blk = self.b.create_block();
                let fast_call_blk = self.b.create_block();
                let slow_blk = self.b.create_block();
                let slow_va = self.b.append_block_param(slow_blk, types::I32);
                let done_blk = self.b.create_block();

                let ba_target = [cranelift_codegen::ir::BlockArg::Value(target_v)];
                self.b.ins().brif(va_ok, check_fn_blk, &[], slow_blk, &ba_target);

                self.b.switch_to_block(check_fn_blk);
                self.b.seal_block(check_fn_blk);
                let fn_ptr = self.b.ins().load(types::I64, mf_trusted(), slot_ptr, 8);
                self.b.ins().brif(fn_ptr, fast_call_blk, &[], slow_blk, &ba_target);

                self.b.switch_to_block(fast_call_blk);
                self.b.seal_block(fast_call_blk);
                let call_inst = self
                    .b
                    .ins()
                    .call_indirect(self.sig_jit_fn, fn_ptr, &[self.cpu, self.mem_base]);
                let actual_ret = self.b.inst_results(call_inst)[0];
                let ret_ok = self.b.ins().icmp(IntCC::Equal, actual_ret, ret_v);
                let ba_actual = [cranelift_codegen::ir::BlockArg::Value(actual_ret)];
                self.b.ins().brif(ret_ok, done_blk, &[], slow_blk, &ba_actual);

                self.b.switch_to_block(slow_blk);
                self.b.seal_block(slow_blk);
                let gv = self.helper_gv(HelperId::CallGuest);
                let fptr = self.b.ins().symbol_value(types::I64, gv);
                self.b
                    .ins()
                    .call_indirect(self.sig_call_guest, fptr, &[self.cpu, self.mem_base, slow_va, ret_v]);
                self.b.ins().jump(done_blk, &[]);

                self.b.switch_to_block(done_blk);
                self.b.seal_block(done_blk);
                self.reload_all_touched_from_cpu();
                Ok(false)
            }
            Mnemonic::Ret | Mnemonic::Retf => {
                let ret_va = self.pop32();
                if ins.op_count() == 1 && ins.op0_kind() == OpKind::Immediate16 {
                    let imm = ins.immediate16() as i64;
                    if imm != 0 {
                        let esp = self.read_gpr32(4);
                        let nesp = self.b.ins().iadd_imm(esp, imm);
                        self.write_gpr32(4, nesp);
                    }
                }
                self.flush_state_to_cpu(true);
                self.b.ins().return_(&[ret_va]);
                Ok(true)
            }
            Mnemonic::Int3 => {
                // Non-fatal debug break / assert(false) in release binaries: treat as NOP.
                Ok(false)
            }
            Mnemonic::Ud2 => {
                let pcv = self.b.ins().iconst(types::I32, pc as i64);
                let mid = self.b.ins().iconst(types::I32, m as u32 as i64);
                let gv = self.helper_gv(HelperId::Unimpl);
                let fptr = self.b.ins().symbol_value(types::I64, gv);
                self.b.ins().call_indirect(self.sig_unimpl, fptr, &[self.cpu, pcv, mid]);
                self.b.ins().trap(cranelift_codegen::ir::TrapCode::unwrap_user(1));
                Ok(true)
            }

            _ => {
                // Unknown instruction: emit runtime diagnostic call (only traps if actually executed!).
                let pcv = self.b.ins().iconst(types::I32, pc as i64);
                let mid = self.b.ins().iconst(types::I32, m as u32 as i64);
                self.flush_all_touched_to_cpu();
                let gv = self.helper_gv(HelperId::Unimpl);
                let fptr = self.b.ins().symbol_value(types::I64, gv);
                self.b.ins().call_indirect(self.sig_unimpl, fptr, &[self.cpu, pcv, mid]);
                self.b.ins().trap(cranelift_codegen::ir::TrapCode::unwrap_user(2));
                Ok(true)
            }
        }
    }

    fn lower_shift(&mut self, ins: &Instruction, m: Mnemonic) {
        let sz = self.op_size(ins, 0);
        let bits = sz * 8;
        let a = self.read_op_sized(ins, 0, sz);
        let raw_cnt = self.read_op_sized(ins, 1, 1);
        let cnt = self.b.ins().band_imm(raw_cnt, 0x1F);
        let ma = self.mask_val(a, sz);

        // Fast path if immediate count == 0
        if matches!(ins.op1_kind(), OpKind::Immediate8) && (ins.immediate8() & 0x1F) == 0 {
            return;
        }

        let is_zero_cnt = self.b.ins().icmp_imm(IntCC::Equal, cnt, 0);
        let res = match m {
            Mnemonic::Shl | Mnemonic::Sal => {
                let a64 = self.b.ins().uextend(types::I64, ma);
                let c64 = self.b.ins().uextend(types::I64, cnt);
                let s = self.b.ins().ishl(a64, c64);
                let s32 = self.b.ins().ireduce(types::I32, s);
                self.mask_val(s32, sz)
            }
            Mnemonic::Shr => {
                let a64 = self.b.ins().uextend(types::I64, ma);
                let c64 = self.b.ins().uextend(types::I64, cnt);
                let s = self.b.ins().ushr(a64, c64);
                self.b.ins().ireduce(types::I32, s)
            }
            _ => {
                // SAR
                let sa = self.sign_extend_to_32(ma, sz);
                let a64 = self.b.ins().sextend(types::I64, sa);
                let c64 = self.b.ins().uextend(types::I64, cnt);
                let s = self.b.ins().sshr(a64, c64);
                let s32 = self.b.ins().ireduce(types::I32, s);
                self.mask_val(s32, sz)
            }
        };

        let final_res = self.b.ins().select(is_zero_cnt, ma, res);
        self.write_op_sized(ins, 0, final_res, sz);

        let live = self.cur_live_flags;
        if live == 0 {
            return;
        }
        // Save old flags in case cnt == 0
        let old_cf = self.b.use_var(self.cf);
        let old_of = self.b.use_var(self.of);
        let old_zf = self.b.use_var(self.zf);
        let old_sf = self.b.use_var(self.sf);
        let old_pf = self.b.use_var(self.pf);

        self.set_szp(res, sz);
        if (live & RflagsBits::ZF) != 0 {
            let nzf = self.b.use_var(self.zf);
            let sel = self.b.ins().select(is_zero_cnt, old_zf, nzf);
            self.b.def_var(self.zf, sel);
        }
        if (live & RflagsBits::SF) != 0 {
            let nsf = self.b.use_var(self.sf);
            let sel = self.b.ins().select(is_zero_cnt, old_sf, nsf);
            self.b.def_var(self.sf, sel);
        }
        if (live & RflagsBits::PF) != 0 {
            let npf = self.b.use_var(self.pf);
            let sel = self.b.ins().select(is_zero_cnt, old_pf, npf);
            self.b.def_var(self.pf, sel);
        }

        if (live & (RflagsBits::CF | RflagsBits::OF)) != 0 {
            let c_minus_1 = self.b.ins().iadd_imm(cnt, -1);
            let new_cf = match m {
                Mnemonic::Shl | Mnemonic::Sal => {
                    // bit (bits - cnt) of ma
                    let bits_v = self.b.ins().iconst(types::I64, bits as i64);
                    let c64 = self.b.ins().uextend(types::I64, cnt);
                    let sh = self.b.ins().isub(bits_v, c64);
                    let a64 = self.b.ins().uextend(types::I64, ma);
                    let shifted = self.b.ins().ushr(a64, sh);
                    let s32 = self.b.ins().ireduce(types::I32, shifted);
                    let in_rng = self.b.ins().icmp_imm(IntCC::UnsignedLessThanOrEqual, cnt, bits as i64);
                    let zero = self.b.ins().iconst(types::I32, 0);
                    let b = self.b.ins().band_imm(s32, 1);
                    self.b.ins().select(in_rng, b, zero)
                }
                Mnemonic::Shr => {
                    let a64 = self.b.ins().uextend(types::I64, ma);
                    let cm1 = self.b.ins().uextend(types::I64, c_minus_1);
                    let shifted = self.b.ins().ushr(a64, cm1);
                    let s32 = self.b.ins().ireduce(types::I32, shifted);
                    let in_rng = self.b.ins().icmp_imm(IntCC::UnsignedLessThanOrEqual, cnt, bits as i64);
                    let zero = self.b.ins().iconst(types::I32, 0);
                    let b = self.b.ins().band_imm(s32, 1);
                    self.b.ins().select(in_rng, b, zero)
                }
                _ => {
                    let sa = self.sign_extend_to_32(ma, sz);
                    let a64 = self.b.ins().sextend(types::I64, sa);
                    let cm1 = self.b.ins().uextend(types::I64, c_minus_1);
                    let shifted = self.b.ins().sshr(a64, cm1);
                    let s32 = self.b.ins().ireduce(types::I32, shifted);
                    self.b.ins().band_imm(s32, 1)
                }
            };
            let sel_cf = self.b.ins().select(is_zero_cnt, old_cf, new_cf);
            self.b.def_var(self.cf, sel_cf);

            if (live & RflagsBits::OF) != 0 {
                let msb_res = self.b.ins().ushr_imm(res, (bits - 1) as i64);
                let msb_res = self.b.ins().band_imm(msb_res, 1);
                let msb_a = self.b.ins().ushr_imm(ma, (bits - 1) as i64);
                let msb_a = self.b.ins().band_imm(msb_a, 1);
                let new_of = match m {
                    Mnemonic::Shl | Mnemonic::Sal => self.b.ins().bxor(msb_res, new_cf),
                    Mnemonic::Shr => msb_a,
                    _ => self.b.ins().iconst(types::I32, 0),
                };
                let sel_of = self.b.ins().select(is_zero_cnt, old_of, new_of);
                self.b.def_var(self.of, sel_of);
            }
        }
    }

    fn lower_rotate(&mut self, ins: &Instruction, m: Mnemonic) {
        let sz = self.op_size(ins, 0);
        let bits = sz * 8;
        let a = self.read_op_sized(ins, 0, sz);
        let ma = self.mask_val(a, sz);
        let raw_cnt = self.read_op_sized(ins, 1, 1);
        let cnt = self.b.ins().band_imm(raw_cnt, 0x1F);
        let is_zero = self.b.ins().icmp_imm(IntCC::Equal, cnt, 0);
        let old_cf = self.b.use_var(self.cf);
        let old_of = self.b.use_var(self.of);

        let (res, new_cf, new_of) = match m {
            Mnemonic::Rol => {
                let c = if bits == 32 {
                    cnt
                } else {
                    self.b.ins().band_imm(cnt, (bits - 1) as i64)
                };
                let bits_v = self.b.ins().iconst(types::I32, bits as i64);
                let rc = self.b.ins().isub(bits_v, c);
                let l = self.b.ins().ishl(ma, c);
                let r = self.b.ins().ushr(ma, rc);
                let cz = self.b.ins().icmp_imm(IntCC::Equal, c, 0);
                let z32 = self.b.ins().iconst(types::I32, 0);
                let r = self.b.ins().select(cz, z32, r);
                let lr = self.b.ins().bor(l, r);
                let out = self.mask_val(lr, sz);
                let ncf = self.b.ins().band_imm(out, 1);
                let msb = self.b.ins().ushr_imm(out, (bits - 1) as i64);
                let msb = self.b.ins().band_imm(msb, 1);
                let nof = self.b.ins().bxor(msb, ncf);
                (out, ncf, nof)
            }
            Mnemonic::Ror => {
                let c = if bits == 32 {
                    cnt
                } else {
                    self.b.ins().band_imm(cnt, (bits - 1) as i64)
                };
                let bits_v = self.b.ins().iconst(types::I32, bits as i64);
                let lc = self.b.ins().isub(bits_v, c);
                let r = self.b.ins().ushr(ma, c);
                let l = self.b.ins().ishl(ma, lc);
                let cz = self.b.ins().icmp_imm(IntCC::Equal, c, 0);
                let z32 = self.b.ins().iconst(types::I32, 0);
                let l = self.b.ins().select(cz, z32, l);
                let lr = self.b.ins().bor(l, r);
                let out = self.mask_val(lr, sz);
                let msb = self.b.ins().ushr_imm(out, (bits - 1) as i64);
                let ncf = self.b.ins().band_imm(msb, 1);
                let msb2 = self.b.ins().ushr_imm(out, (bits - 2) as i64);
                let msb2 = self.b.ins().band_imm(msb2, 1);
                let nof = self.b.ins().bxor(ncf, msb2);
                (out, ncf, nof)
            }
            Mnemonic::Rcl => {
                // (bits + 1)-bit rotation through CF using I64
                let mod_v = self.b.ins().iconst(types::I32, (bits + 1) as i64);
                let c = self.b.ins().urem(cnt, mod_v);
                let c64 = self.b.ins().uextend(types::I64, c);
                let a64 = self.b.ins().uextend(types::I64, ma);
                let cf64 = self.b.ins().uextend(types::I64, old_cf);
                let cf_hi = self.b.ins().ishl_imm(cf64, bits as i64);
                let wide = self.b.ins().bor(a64, cf_hi);
                let l = self.b.ins().ishl(wide, c64);
                let bp1 = self.b.ins().iconst(types::I64, (bits + 1) as i64);
                let rc = self.b.ins().isub(bp1, c64);
                let r = self.b.ins().ushr(wide, rc);
                let cz = self.b.ins().icmp_imm(IntCC::Equal, c, 0);
                let z64 = self.b.ins().iconst(types::I64, 0);
                let r = self.b.ins().select(cz, z64, r);
                let rot = self.b.ins().bor(l, r);
                let rot32 = self.b.ins().ireduce(types::I32, rot);
                let out = self.mask_val(rot32, sz);
                let ncf64 = self.b.ins().ushr_imm(rot, bits as i64);
                let ncf32 = self.b.ins().ireduce(types::I32, ncf64);
                let ncf = self.b.ins().band_imm(ncf32, 1);
                let msb_sh = self.b.ins().ushr_imm(out, (bits - 1) as i64);
                let msb = self.b.ins().band_imm(msb_sh, 1);
                let nof = self.b.ins().bxor(msb, ncf);
                (out, ncf, nof)
            }
            _ => {
                // RCR
                let mod_v = self.b.ins().iconst(types::I32, (bits + 1) as i64);
                let c = self.b.ins().urem(cnt, mod_v);
                let c64 = self.b.ins().uextend(types::I64, c);
                let a64 = self.b.ins().uextend(types::I64, ma);
                let cf64 = self.b.ins().uextend(types::I64, old_cf);
                let cf_hi = self.b.ins().ishl_imm(cf64, bits as i64);
                let wide = self.b.ins().bor(a64, cf_hi);
                let r = self.b.ins().ushr(wide, c64);
                let bp1 = self.b.ins().iconst(types::I64, (bits + 1) as i64);
                let lc = self.b.ins().isub(bp1, c64);
                let l = self.b.ins().ishl(wide, lc);
                let cz = self.b.ins().icmp_imm(IntCC::Equal, c, 0);
                let z64 = self.b.ins().iconst(types::I64, 0);
                let l = self.b.ins().select(cz, z64, l);
                let rot = self.b.ins().bor(l, r);
                let rot32 = self.b.ins().ireduce(types::I32, rot);
                let out = self.mask_val(rot32, sz);
                let ncf64 = self.b.ins().ushr_imm(rot, bits as i64);
                let ncf32 = self.b.ins().ireduce(types::I32, ncf64);
                let ncf = self.b.ins().band_imm(ncf32, 1);
                let msb_sh = self.b.ins().ushr_imm(out, (bits - 1) as i64);
                let msb = self.b.ins().band_imm(msb_sh, 1);
                let msb2_sh = self.b.ins().ushr_imm(out, (bits - 2) as i64);
                let msb2 = self.b.ins().band_imm(msb2_sh, 1);
                let nof = self.b.ins().bxor(msb, msb2);
                (out, ncf, nof)
            }
        };

        let sel_out = self.b.ins().select(is_zero, ma, res);
        self.write_op_sized(ins, 0, sel_out, sz);
        let sel_cf = self.b.ins().select(is_zero, old_cf, new_cf);
        let sel_of = self.b.ins().select(is_zero, old_of, new_of);
        self.b.def_var(self.cf, sel_cf);
        self.b.def_var(self.of, sel_of);
    }

    fn lower_double_shift(&mut self, ins: &Instruction, is_left: bool) {
        let sz = self.op_size(ins, 0);
        let bits = sz * 8;
        let dst_raw = self.read_op_sized(ins, 0, sz);
        let dst = self.mask_val(dst_raw, sz);
        let src_raw = self.read_op_sized(ins, 1, sz);
        let src = self.mask_val(src_raw, sz);
        let raw_cnt = self.read_op_sized(ins, 2, 1);
        let cnt = self.b.ins().band_imm(raw_cnt, 0x1F);
        let is_zero = self.b.ins().icmp_imm(IntCC::Equal, cnt, 0);

        let d64 = self.b.ins().uextend(types::I64, dst);
        let s64 = self.b.ins().uextend(types::I64, src);
        let c64 = self.b.ins().uextend(types::I64, cnt);

        let (res, new_cf) = if is_left {
            // SHLD: (dst << bits | src) << cnt >> bits
            let hi = self.b.ins().ishl_imm(d64, bits as i64);
            let comb = self.b.ins().bor(hi, s64);
            let sh = self.b.ins().ishl(comb, c64);
            let r64 = self.b.ins().ushr_imm(sh, bits as i64);
            let r64_32 = self.b.ins().ireduce(types::I32, r64);
            let r32 = self.mask_val(r64_32, sz);
            let b2 = self.b.ins().iconst(types::I64, (bits * 2) as i64);
            let cf_sh = self.b.ins().isub(b2, c64);
            let cf_bit = self.b.ins().ushr(comb, cf_sh);
            let cf32 = self.b.ins().ireduce(types::I32, cf_bit);
            let ncf = self.b.ins().band_imm(cf32, 1);
            (r32, ncf)
        } else {
            // SHRD: (src << bits | dst) >> cnt
            let hi = self.b.ins().ishl_imm(s64, bits as i64);
            let comb = self.b.ins().bor(hi, d64);
            let sh = self.b.ins().ushr(comb, c64);
            let sh32 = self.b.ins().ireduce(types::I32, sh);
            let r32 = self.mask_val(sh32, sz);
            let cm1 = self.b.ins().iadd_imm(c64, -1);
            let cf_bit = self.b.ins().ushr(comb, cm1);
            let cf32 = self.b.ins().ireduce(types::I32, cf_bit);
            let ncf = self.b.ins().band_imm(cf32, 1);
            (r32, ncf)
        };

        let sel = self.b.ins().select(is_zero, dst, res);
        self.write_op_sized(ins, 0, sel, sz);
        let old_cf = self.b.use_var(self.cf);
        let old_zf = self.b.use_var(self.zf);
        let old_sf = self.b.use_var(self.sf);
        let old_pf = self.b.use_var(self.pf);
        self.set_szp(res, sz);
        let nzf = self.b.use_var(self.zf);
        let nsf = self.b.use_var(self.sf);
        let npf = self.b.use_var(self.pf);
        let szf = self.b.ins().select(is_zero, old_zf, nzf);
        let ssf = self.b.ins().select(is_zero, old_sf, nsf);
        let spf = self.b.ins().select(is_zero, old_pf, npf);
        let scf = self.b.ins().select(is_zero, old_cf, new_cf);
        self.b.def_var(self.zf, szf);
        self.b.def_var(self.sf, ssf);
        self.b.def_var(self.pf, spf);
        self.b.def_var(self.cf, scf);
    }

    fn lower_bit_test(&mut self, ins: &Instruction, m: Mnemonic) {
        let sz = self.op_size(ins, 0);
        let bits = sz * 8;
        let bit_idx = if ins.op1_kind() == OpKind::Immediate8 {
            self.b.ins().iconst(types::I32, ins.immediate8() as i64)
        } else {
            let b_raw = self.read_op_sized(ins, 1, sz);
            self.sign_extend_to_32(b_raw, sz)
        };

        if ins.op0_kind() == OpKind::Memory {
            let mut ea = self.compute_ea32(ins);
            if ins.op1_kind() != OpKind::Immediate8 {
                let word_off = self.b.ins().sshr_imm(bit_idx, if sz == 2 { 4 } else { 5 });
                let byte_off = self.b.ins().ishl_imm(word_off, if sz == 2 { 1 } else { 2 });
                ea = self.b.ins().iadd(ea, byte_off);
            }
            let ptr = self.guest_to_host(ea);
            let val = self.load_mem_sized(ptr, sz);
            let pos = self.b.ins().band_imm(bit_idx, (bits - 1) as i64);
            let sh = self.b.ins().ushr(val, pos);
            let cf = self.b.ins().band_imm(sh, 1);
            self.b.def_var(self.cf, cf);
            if m != Mnemonic::Bt {
                let one = self.b.ins().iconst(types::I32, 1);
                let mask = self.b.ins().ishl(one, pos);
                let nv = match m {
                    Mnemonic::Bts => self.b.ins().bor(val, mask),
                    Mnemonic::Btr => {
                        let nm = self.b.ins().bnot(mask);
                        self.b.ins().band(val, nm)
                    }
                    _ => self.b.ins().bxor(val, mask),
                };
                self.store_mem_sized(ptr, nv, sz);
            }
        } else {
            let val = self.read_op_sized(ins, 0, sz);
            let pos = self.b.ins().band_imm(bit_idx, (bits - 1) as i64);
            let sh = self.b.ins().ushr(val, pos);
            let cf = self.b.ins().band_imm(sh, 1);
            self.b.def_var(self.cf, cf);
            if m != Mnemonic::Bt {
                let one = self.b.ins().iconst(types::I32, 1);
                let mask = self.b.ins().ishl(one, pos);
                let nv = match m {
                    Mnemonic::Bts => self.b.ins().bor(val, mask),
                    Mnemonic::Btr => {
                        let nm = self.b.ins().bnot(mask);
                        self.b.ins().band(val, nm)
                    }
                    _ => self.b.ins().bxor(val, mask),
                };
                self.write_op_sized(ins, 0, nv, sz);
            }
        }
    }
}

/// Build a Cranelift `TargetIsa` for `aarch64-linux-android` (used for host ARM64 cross-verification).
pub fn aarch64_android_isa() -> &'static dyn cranelift_codegen::isa::TargetIsa {
    static ISA: OnceLock<std::sync::Arc<dyn cranelift_codegen::isa::TargetIsa>> = OnceLock::new();
    ISA.get_or_init(|| {
        let mut fb = settings::builder();
        fb.set("opt_level", "speed").unwrap();
        fb.set("is_pic", "false").unwrap();
        let triple: target_lexicon::Triple = "aarch64-linux-android".parse().unwrap();
        let isa_builder = cranelift_codegen::isa::lookup(triple).expect("aarch64 isa missing");
        let flags = settings::Flags::new(fb);
        isa_builder
            .finish(flags)
            .expect("failed to build aarch64 TargetIsa")
    })
    .as_ref()
}

/// Compile a decoded x86-32 CFG into position-independent relocatable machine code for `isa`.
pub fn compile_function_for_isa(
    decoded: &DecodedFunction,
    isa: &dyn cranelift_codegen::isa::TargetIsa,
) -> Result<CompiledCode, String> {
    let mut usage = compute_function_usage(decoded);
    let (live_flags, entry_live_in, entry_kills_arith) = compute_live_flags(decoded);
    usage.entry_reads_flags = entry_live_in != 0;
    usage.entry_kills_arith = entry_kills_arith;

    let mut ctx = Context::new();
    ctx.func.name = UserFuncName::user(0, decoded.entry);
    ctx.func.signature = Signature::new(CallConv::triple_default(isa.triple()));
    ctx.func.signature.params.push(AbiParam::new(types::I64)); // cpu
    ctx.func.signature.params.push(AbiParam::new(types::I64)); // mem_base
    ctx.func.signature.returns.push(AbiParam::new(types::I32)); // next_va

    let mut fb_ctx = FunctionBuilderContext::new();
    {
        let mut b = FunctionBuilder::new(&mut ctx.func, &mut fb_ctx);
        let entry_blk = b.create_block();
        b.append_block_params_for_function_params(entry_blk);
        b.switch_to_block(entry_blk);

        let cpu = b.block_params(entry_blk)[0];
        let mem_base = b.block_params(entry_blk)[1];

        let mut regs = [Variable::from_u32(0); 8];
        for i in 0..8 {
            regs[i] = b.declare_var(types::I32);
        }
        let mut xmms = [Variable::from_u32(0); 8];
        if usage.used_xmms != 0 {
            for i in 0..8 {
                xmms[i] = b.declare_var(types::I8X16);
            }
        }
        let cf = b.declare_var(types::I32);
        let zf = b.declare_var(types::I32);
        let sf = b.declare_var(types::I32);
        let of = b.declare_var(types::I32);
        let pf = b.declare_var(types::I32);
        let af = b.declare_var(types::I32);
        let df = b.declare_var(types::I32);

        let cc = CallConv::triple_default(isa.triple());
        let mk_sig = |b: &mut FunctionBuilder, params: &[types::Type], ret: Option<types::Type>| {
            let mut s = Signature::new(cc);
            for &p in params {
                s.params.push(AbiParam::new(p));
            }
            if let Some(r) = ret {
                s.returns.push(AbiParam::new(r));
            }
            b.import_signature(s)
        };

        let sig_call_guest = mk_sig(&mut b, &[types::I64, types::I64, types::I32, types::I32], None);
        let sig_jit_fn = mk_sig(&mut b, &[types::I64, types::I64], Some(types::I32));
        let sig_div32 = mk_sig(&mut b, &[types::I64, types::I32, types::I32, types::I32], None);
        let sig_mul_ext = mk_sig(&mut b, &[types::I64, types::I32, types::I32, types::I32], Some(types::I32));
        let sig_rep = mk_sig(&mut b, &[types::I64, types::I64, types::I32, types::I32, types::I32], None);
        let sig_cpu_only = mk_sig(&mut b, &[types::I64], None);
        let sig_cmpxchg = mk_sig(&mut b, &[types::I64, types::I64, types::I32, types::I32, types::I32], None);
        let sig_cmpxchg8b = mk_sig(&mut b, &[types::I64, types::I64, types::I32], None);
        let sig_xadd = mk_sig(&mut b, &[types::I64, types::I64, types::I32, types::I32, types::I32], Some(types::I32));
        let sig_u32_u32 = mk_sig(&mut b, &[types::I64, types::I64, types::I32, types::I32], None);
        let sig_unimpl = mk_sig(&mut b, &[types::I64, types::I32, types::I32], None);

        let mut blocks = HashMap::with_capacity(decoded.block_starts.len());
        for &start in &decoded.block_starts {
            if decoded.instructions.contains_key(&start) {
                blocks.insert(start, b.create_block());
            }
        }

        let mut lower = Lowerer {
            b: &mut b,
            cpu,
            mem_base,
            regs,
            xmms,
            tbl_base: None,
            last_cmp: None,
            cf,
            zf,
            sf,
            of,
            pf,
            af,
            df,
            blocks,
            cur_live_flags: ALL_ARITH_FLAGS,
            usage,
            helper_gvs: [None; HELPER_COUNT],
            sig_call_guest,
            sig_jit_fn,
            sig_div32,
            sig_mul_ext,
            sig_rep,
            sig_cpu_only,
            sig_cmpxchg,
            sig_cmpxchg8b,
            sig_xadd,
            sig_u32_u32,
            sig_unimpl,
        };

        lower.load_state_from_cpu();
        let first_blk = lower.blocks[&decoded.entry];
        lower.b.ins().jump(first_blk, &[]);
        lower.b.seal_block(entry_blk);

        let mut sorted_starts: Vec<u32> = lower.blocks.keys().copied().collect();
        sorted_starts.sort_unstable();

        for &start_pc in &sorted_starts {
            let blk = lower.blocks[&start_pc];
            lower.b.switch_to_block(blk);
            lower.last_cmp = None;

            let mut pc = start_pc;
            let mut terminated = false;

            while let Some(ins) = decoded.instructions.get(&pc) {
                if pc != start_pc && lower.blocks.contains_key(&pc) {
                    let next_blk = lower.blocks[&pc];
                    lower.b.ins().jump(next_blk, &[]);
                    terminated = true;
                    break;
                }
                lower.cur_live_flags = live_flags.get(&pc).copied().unwrap_or(ALL_ARITH_FLAGS);
                let ended = lower.lower_insn(ins)?;
                if ended {
                    terminated = true;
                    break;
                }
                pc = ins.next_ip() as u32;
            }

            if !terminated {
                let tv = lower.b.ins().iconst(types::I32, pc as i64);
                lower.emit_tail(tv);
            }
        }

        lower.b.seal_all_blocks();
        drop(lower);
        b.finalize(isa.frontend_config());
    }

    let (bytes, raw_relocs) = {
        let compiled = ctx
            .compile(isa, &mut Default::default())
            .map_err(|e| format!("cranelift compile error: {e:?}"))?;

        let mut raw_relocs = Vec::with_capacity(compiled.buffer.relocs().len());
        for r in compiled.buffer.relocs() {
            if r.kind != Reloc::Abs8 || r.addend != 0 {
                return Err(format!(
                    "unsupported reloc kind {:?} addend={} in 0x{:08x}",
                    r.kind, r.addend, decoded.entry
                ));
            }
            match &r.target {
                RelocTarget::ExternalName(ExternalName::User(uref)) => {
                    raw_relocs.push((r.offset, *uref));
                }
                other => {
                    return Err(format!(
                        "unexpected non-user reloc target {other:?} in 0x{:08x}",
                        decoded.entry
                    ));
                }
            }
        }
        (compiled.code_buffer().to_vec(), raw_relocs)
    };

    let relocs: Vec<(u32, u16)> = raw_relocs
        .into_iter()
        .map(|(off, uref)| (off, ctx.func.params.user_named_funcs()[uref].index as u16))
        .collect();

    Ok(CompiledCode { bytes, relocs })
}

/// Compile a decoded x86-32 CFG into position-independent relocatable host machine code.
pub fn compile_function(decoded: &DecodedFunction) -> Result<CompiledCode, String> {
    compile_function_for_isa(decoded, host_isa())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::decoder::MappedPe32;

    fn make_code_pe(code: &[u8]) -> (Vec<u8>, MappedPe32) {
        let mut img = vec![0u8; 0x2000];
        img[0x1000..0x1000 + code.len()].copy_from_slice(code);
        let pe = MappedPe32 {
            base: 0x0040_0000,
            bytes: img.as_ptr(),
            size: img.len(),
            code_lo: 0x0040_1000,
            code_hi: 0x0040_1000 + code.len() as u32,
        };
        (img, pe)
    }

    #[test]
    fn compile_x86_32_to_host_and_aarch64() {
        // Simple x86-32 function: mov eax, [esp+4]; add eax, [esp+8]; shl eax, 1; ret
        let code: &[u8] = &[
            0x8B, 0x44, 0x24, 0x04, // mov eax, [esp+4]
            0x03, 0x44, 0x24, 0x08, // add eax, [esp+8]
            0xD1, 0xE0,             // shl eax, 1
            0xC3,                   // ret
        ];
        let (_img, pe) = make_code_pe(code);
        let dec = crate::decoder::decode_function(&pe, 0x0040_1000, |_| false).unwrap();
        let host_c = compile_function(&dec).unwrap();
        assert!(!host_c.bytes.is_empty());
        let arm_c = compile_function_for_isa(&dec, aarch64_android_isa()).unwrap();
        assert!(!arm_c.bytes.is_empty());
        assert_eq!(arm_c.bytes.len() % 4, 0);
    }

    #[test]
    fn compile_sse2_and_x87_to_aarch64() {
        // xorps xmm0, xmm0; addps xmm0, xmm1; fld1; fadd st(0), st(0); fstp dword ptr [eax]; ret
        let code: &[u8] = &[
            0x0F, 0x57, 0xC0,       // xorps xmm0, xmm0
            0x0F, 0x58, 0xC1,       // addps xmm0, xmm1
            0xD9, 0xE8,             // fld1
            0xD8, 0xC0,             // fadd st(0), st(0)
            0xD9, 0x18,             // fstp dword ptr [eax]
            0xC3,                   // ret
        ];
        let (_img, pe) = make_code_pe(code);
        let dec = crate::decoder::decode_function(&pe, 0x0040_1000, |_| false).unwrap();
        let arm_c = compile_function_for_isa(&dec, aarch64_android_isa()).unwrap();
        assert!(!arm_c.bytes.is_empty());
        assert_eq!(arm_c.bytes.len() % 4, 0);
        // Must have reloc for X87Op helper
        assert!(!arm_c.relocs.is_empty());
    }

    /// Optional full-binary ARM64 Cranelift codegen sweep driven by environment variables
    /// (`AC_SWEEP_EXE`, `AC_SWEEP_BINK`, `AC_SWEEP_VAS`). Zero game paths in source.
    #[test]
    #[ignore]
    fn sweep_aarch64_from_env() {
        let exe_path = std::env::var("AC_SWEEP_EXE").expect("set AC_SWEEP_EXE");
        let bink_path = std::env::var("AC_SWEEP_BINK").ok();
        let vas_path = std::env::var("AC_SWEEP_VAS").expect("set AC_SWEEP_VAS");

        fn map_pe_file(path: &str, base: u32) -> (Vec<u8>, MappedPe32) {
            let raw = std::fs::read(path).expect("read PE");
            let pe_off = u32::from_le_bytes(raw[0x3c..0x40].try_into().unwrap()) as usize;
            let nsec = u16::from_le_bytes(raw[pe_off + 6..pe_off + 8].try_into().unwrap()) as usize;
            let opt_sz = u16::from_le_bytes(raw[pe_off + 20..pe_off + 22].try_into().unwrap()) as usize;
            let opt = pe_off + 24;
            let img_sz = u32::from_le_bytes(raw[opt + 56..opt + 60].try_into().unwrap()) as usize;
            let hdr_sz = u32::from_le_bytes(raw[opt + 60..opt + 64].try_into().unwrap()) as usize;
            let mut img = vec![0u8; img_sz];
            let hc = hdr_sz.min(raw.len()).min(img_sz);
            img[..hc].copy_from_slice(&raw[..hc]);
            let sec_off = opt + opt_sz;
            for i in 0..nsec {
                let s = sec_off + i * 40;
                let vsz = u32::from_le_bytes(raw[s + 8..s + 12].try_into().unwrap()) as usize;
                let rva = u32::from_le_bytes(raw[s + 12..s + 16].try_into().unwrap()) as usize;
                let rsz = u32::from_le_bytes(raw[s + 16..s + 20].try_into().unwrap()) as usize;
                let roff = u32::from_le_bytes(raw[s + 20..s + 24].try_into().unwrap()) as usize;
                let n = rsz.min(if vsz == 0 { rsz } else { vsz }).min(raw.len().saturating_sub(roff)).min(img_sz.saturating_sub(rva));
                img[rva..rva + n].copy_from_slice(&raw[roff..roff + n]);
            }
            let pe = unsafe { MappedPe32::from_memory(base, img.as_ptr(), img.len()) };
            (img, pe)
        }

        let (_exe_img, exe_pe) = map_pe_file(&exe_path, 0x0040_0000);
        let bink_mapped = bink_path.as_deref().map(|p| map_pe_file(p, 0x1800_0000));
        let isa = aarch64_android_isa();
        let text = std::fs::read_to_string(&vas_path).expect("read vas");
        let mut ok = 0usize;
        let mut errs = 0usize;
        let mut total_bytes = 0usize;
        for line in text.lines() {
            let s = line.trim();
            if s.is_empty() { continue; }
            let va = u32::from_str_radix(s.trim_start_matches("0x"), 16).unwrap();
            let pe = if va >= 0x1800_0000 {
                match bink_mapped.as_ref() {
                    Some((_, bp)) => bp,
                    Option::None => continue,
                }
            } else {
                &exe_pe
            };
            match crate::decoder::decode_function(pe, va, |_| false)
                .and_then(|d| compile_function_for_isa(&d, isa))
            {
                Ok(c) => {
                    assert_eq!(c.bytes.len() % 4, 0);
                    total_bytes += c.bytes.len();
                    ok += 1;
                }
                Err(e) => {
                    eprintln!("AARCH64 SWEEP ERR va=0x{va:08x}: {e}");
                    errs += 1;
                }
            }
        }
        eprintln!("AARCH64_SWEEP_RESULT ok={ok} errs={errs} arm64_bytes={total_bytes}");
        assert_eq!(errs, 0);
    }
}
