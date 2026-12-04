#include "llvm/ADT/Statistic.h" // For the STATISTIC macro.
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/VectorUtils.h"
#include "llvm/IR/Constants.h"         // For ConstantData, for instance.
#include "llvm/IR/DebugInfoMetadata.h" // For DILocation
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h" // To use the iterator instructions(f)
#include "llvm/IR/Instructions.h" // To have access to the Instructions.
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Pass.h"
#include "llvm/Support/Debug.h" // To print error messages.
#include "llvm/Support/Debug.h"
#include "llvm/Support/raw_ostream.h" // For dbgs()
#include "llvm/Transforms/Scalar/EarlyCSE.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

#include <fstream>
#include <iostream>
#include <set>
#include <stack>

using std::set;
using std::stack;

#include "Identify.h"

#define DEBUG_TYPE "Identify"

bool Identify::is_arith_inst_of_interest(Instruction *I) {
  switch (I->getOpcode()) {
  case Instruction::Add:
  case Instruction::Sub:
  case Instruction::Mul:
  case Instruction::UDiv:
  case Instruction::SDiv:
  case Instruction::Shl:
  case Instruction::LShr:
  case Instruction::AShr:
  // case Instruction::And:
  case Instruction::Or:
  case Instruction::Xor:
  case Instruction::FAdd:
  case Instruction::FSub:
  case Instruction::FMul:
  case Instruction::FDiv:
    return true;
  default:
    return false;
  }
}

Value *Identify::get_identity(const Geps &g) {
  Instruction *I = g.get_instruction();
  switch (I->getOpcode()) {
  case Instruction::Add:
  case Instruction::Sub:
  case Instruction::Xor:
  //
  case Instruction::Shl:
  case Instruction::LShr:
  case Instruction::AShr:
    return ConstantInt::get(I->getType(), 0);
  //
  case Instruction::Mul:
  case Instruction::UDiv:
  case Instruction::SDiv:
    return ConstantInt::get(I->getType(), 1);
  //
  case Instruction::FAdd:
  case Instruction::FSub:
    return ConstantFP::get(I->getType(), 0.0);
  case Instruction::FMul:
  case Instruction::FDiv:
    return ConstantFP::get(I->getType(), 1.0);

  case Instruction::And:
  case Instruction::Or:
    return g.get_p_before();
  default:
    std::string str = "Instruction not supported: ";
    llvm::raw_string_ostream rso(str);
    I->print(rso);
    llvm_unreachable(str.c_str());
  }
}

bool Identify::can_insert_if(const Geps &g) {
  // v is the operand that is not *p
  if (Constant *c = dyn_cast<Constant>(g.get_v())) {
    if (c != get_identity(g))
      return false;
  }

  // I truly believe that instCombine previously spotted and removed any
  // easy optimization involving identity, like:
  //  I: *p = *p + 0
  //  I: *p = *p * 1
  // I am writting the code below just for the peace of mind

  // We already know here that c == identity for the given operation.
  // Let's just compare if c is in the correct spot. For instance, we can't
  // optimize the instruction below.
  //  I: *p = 0 - *p

  unsigned v_pos = g.get_v_pos();
  Instruction *I = g.get_instruction();

  switch (I->getOpcode()) {
  case Instruction::Add:
  case Instruction::FAdd:
  case Instruction::Mul:
  case Instruction::FMul:
  case Instruction::Xor:
  case Instruction::And:
  case Instruction::Or:
    // Commutativity. The pos of v doesn't matter!
    //  *p + v = v + *p
    //  *p * v = v * *p
    return true;
  case Instruction::Sub:
  case Instruction::FSub:
  case Instruction::Shl:
  case Instruction::LShr:
  case Instruction::AShr:
  case Instruction::UDiv:
  case Instruction::SDiv:
  case Instruction::FDiv:
    // true only if v == SECOND:
    //  *p - v != v - *p
    //  *p/v != v/*p
    return (v_pos == SECOND) ? true : false;
  
  default:
    std::string str = "Error (can_insert_if): ";
    llvm::raw_string_ostream rso(str);
    I->print(rso);
    llvm_unreachable(str.c_str());
  }

  return true;
}

//

std::optional<StoreInst *> Identify::can_reach_store(Instruction *I) {
  assert(is_arith_inst_of_interest(I));

  for (Value *op : I->users()) {
    if (StoreInst *si = dyn_cast<StoreInst>(op)) {
      if (I->getParent() == si->getParent()) // The store should be in the same basic block
        return si;
    }
  }

  return std::nullopt;
}

// Let's just check if the operands of the two instructiosn are the same
bool Identify::check_operands_equals(const Value *vu, const Value *vv) {
  if (vu == vv)
    return true;

  if (!isa<Instruction>(vu) || !isa<Instruction>(vv))
    return false;

  const Instruction *u = dyn_cast<Instruction>(vu);
  const Instruction *v = dyn_cast<Instruction>(vv);

  if (u->getNumOperands() != v->getNumOperands())
    return false;

  for (unsigned i = 0; i < u->getNumOperands(); i++)
    if (u->getOperand(i) != v->getOperand(i))
      return false;

  // Insane check
  if (u->getType() != v->getType())
    return false;

  return true;
}

// This method checks if op was produced by a LoadInst whose
// the pointer loaded is the same as the dest_gep
// Given that every GetElementPtrInst has a %base pointer as
// as well as an %offset, we just compare them.
std::optional<GetElementPtrInst *> Identify::check_op(LoadInst *li,
                                                 GetElementPtrInst *dest_gep) {

  GetElementPtrInst *op_gep = nullptr;

  // To-Do: Check for other types? I know that %ptr can be a global variable
  if (BitCastInst *bit = dyn_cast<BitCastInst>(li->getPointerOperand())){
    if (isa<GetElementPtrInst>(bit->getOperand(0)))
      op_gep = cast<GetElementPtrInst>(bit->getOperand(0));
    else
      return std::nullopt;
  }
  else if (isa<GetElementPtrInst>(li->getPointerOperand())){
    op_gep = cast<GetElementPtrInst>(li->getPointerOperand());
  }
  else {
    return std::nullopt;
  }

  // To-Do, check for types other than GetElementPtrInst
  // if (!isa<GetElementPtrInst>(li->getPointerOperand()))
    // return std::nullopt;

  // GetElementPtrInst *op_gep =
      // cast<GetElementPtrInst>(li->getPointerOperand());

  // Check 4: Pointers should be from the same basic block
  if (dest_gep->getParent() != op_gep->getParent())
    return std::nullopt;

  // Check 5: both geps should have the same type
  if (dest_gep->getType() != op_gep->getType())
    return std::nullopt;

  // errs() << *dest_gep << "\n";
  // errs() << *op_gep << "\n";

  if (dest_gep->getNumOperands() != op_gep->getNumOperands())
    return std::nullopt;

  // Check the base pointers first
  if (dest_gep->getPointerOperand() != op_gep->getPointerOperand())
    return std::nullopt;

  for (unsigned i = 1; i < dest_gep->getNumOperands(); i++) {
    if (!check_operands_equals(dest_gep->getOperand(i), op_gep->getOperand(i)))
      return std::nullopt;
  }

  return op_gep;
}

// Iterate backwards to find a LoadInst from the instruction *I
// Notes:
//  - We only iterate on instructions of the sabe BasicBlock of I
//  - We only skip conversion operations: trunc, zext, sitofp, ...
//
// Question: Can one find two or more load insts walking backwards?
// I tend to say that the answer is no! Because one apply early-cse
// before this optimization. Therefore, if there are two or more loads
// with the same GEP as pointer operands, early-cse would merge them!
//
LoadInst* Identify::find_load_inst(Value *V) {

  if (LoadInst *load = dyn_cast<LoadInst>(V)){
    return load;
  }
  else if (CastInst *cast = dyn_cast<CastInst>(V)){
    assert(cast->getNumOperands() == 1);
    return find_load_inst(cast->getOperand(0));
  }
  
  return nullptr;

}

std::optional<Geps> Identify::good_to_go(Instruction *I) {
  // Given I as:
  //  I: %p_new = op %p_old, %v
  //
  // There are 5 conditions that should be met in order for a match to happen:
  //  1. `I` should be an arithmetic instruction of interest
  //
  //  2. %p_new MUST be used in a store:
  //    store %p_new, %ptr
  //
  //  3. %v MUST be a LoadInst. Otherwise, one can have a case like the one above:
  //      *C = *C x alpha + *B x beta
  //    Even if *B x beta is 0, we can't optimize this instruction because *C x alpha already
  //    changes the value of *C. (Ref. symm.c)
  //
  //  4. Both instructions must be on the same basic block!
  //      while (x > 0) {
  //        y = gep p, 0, x
  //      }
  //      ...
  //      z = gep p, 0, x
  //    In the case above, geps are the same but the first one will
  //    not have the same value all the time! Therefore, it's important
  //    that we only check for geps that are only on the same basic block!
  //
  //  5. Both geps should be of the same type!
  //       p = global int
  //       y = gep p, 0, x
  //       z = gep cast p to char*, 0, x
  //     In the case above, both geps will hold diferent values since the first
  //     is a gep for an int* and the second for a char*
  //
  //  Idea: Use RangeAnalysis here to check the offset? Maybe!?
  //  If we use RangeAnalysis, we can drop check 4 when the base pointers are
  //  the same
  //
  //  Tip: -early-cse makes the analysis easier because it remove redundant computations

  // Check 1
  if (!is_arith_inst_of_interest(I))
    return std::nullopt;

  // Check 2
  std::optional<StoreInst *> store = can_reach_store(I);
  if (!store)
    return std::nullopt;

  GetElementPtrInst *dest_gep = nullptr;

  // To-Do: Check for other types? I know that %ptr can be a global variable
  if (BitCastInst *bit = dyn_cast<BitCastInst>((*store)->getPointerOperand())){
    if (isa<GetElementPtrInst>(bit->getOperand(0)))
      dest_gep = cast<GetElementPtrInst>(bit->getOperand(0));
    else
      return std::nullopt;
  }
  else if (isa<GetElementPtrInst>((*store)->getPointerOperand())){
    dest_gep = cast<GetElementPtrInst>((*store)->getPointerOperand());
  }
  else {
    return std::nullopt;
  }

  // Perform a check on both operands
  for (unsigned num_op = 0; num_op < 2; ++num_op) {

    // Check 3
    LoadInst *load = find_load_inst(I->getOperand(num_op));
    if (load == nullptr)
      continue;

    // Check 4: Same basic block
    if (load->getParent() != I->getParent())
      continue;

    // Check 5:
    if (std::optional<GetElementPtrInst *> op_gep = check_op(load, dest_gep)) {
      return Geps(dest_gep, *op_gep, *store, load, I, num_op + 1);
    }

  }

  return std::nullopt;
}

//

llvm::SmallVector<Geps, 10> Identify::get_instructions_of_interest() {
  return instructions_of_interest;
}

void Identify::set_loop_depth(LoopInfo *LI, Geps &g){
  BasicBlock *BB = g.get_instruction()->getParent();
  unsigned depth = LI->getLoopDepth(BB);
  g.set_loop_depth(depth);
}

bool Identify::runOnFunction(Function &F) {

  // Grab loop info
  LoopInfo *LI = &getAnalysis<LoopInfoWrapperPass>().getLoopInfo();

  instructions_of_interest.clear();

  for (auto &BB : F) {
    for (auto &I : BB) {
      if (std::optional<Geps> g = good_to_go(&I)) {
        if (can_insert_if(*g)){
          instructions_of_interest.push_back(*g);
        }
      }
    }
  }

  for(Geps &g : instructions_of_interest)
    set_loop_depth(LI, g);

  for (const Geps g : instructions_of_interest) {
    const Instruction *I = g.get_instruction();
    const DebugLoc &loc = I->getDebugLoc();
    if (loc) {
      auto *Scope = cast<DIScope>(loc.getScope());
      LLVM_DEBUG(dbgs() << *I << " [" << Scope->getFilename() << ":" << loc.getLine()
                   << "]"
                   << "\n");
    }
  }

  return false;
}

void Identify::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.addRequired<LoopInfoWrapperPass>();
  AU.addRequired<DominatorTreeWrapperPass>();
  AU.addRequired<PostDominatorTreeWrapperPass>();
  AU.setPreservesAll();
}

char Identify::ID = 0;
static RegisterPass<Identify> X("Identify", "Find pattern *p = *p `op` v");
