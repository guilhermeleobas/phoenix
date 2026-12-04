#include "llvm/ADT/Statistic.h"  // For the STATISTIC macro.
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/VectorUtils.h"
#include "llvm/IR/Constants.h"          // For ConstantData, for instance.
#include "llvm/IR/DebugInfoMetadata.h"  // For DILocation
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"  // To use the iterator instructions(f)
#include "llvm/IR/Instructions.h"  // To have access to the Instructions.
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Pass.h"
#include "llvm/Support/Debug.h"  // To print error messages.
#include "llvm/Support/Debug.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"  // For dbgs()
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Cloning.h"

#include <queue>
#include <algorithm>    // std::reverse

#include "../Identify/Geps.h"
#include "NodeSet.h"
#include "ReachableNodes.h"
#include "insertIf.h"
#include "utils.h"

#define DEBUG_TYPE "DAG"

using namespace llvm;

namespace phoenix {

llvm::SmallVector<Instruction *, 10> mark_instructions_to_be_moved(StoreInst *store) {
  std::queue<Instruction *> q;
  llvm::SmallVector<Instruction *, 10> marked;

  for (Value *v : store->operands()) {
    if (Instruction *i = dyn_cast<Instruction>(v)) {
      q.push(i);
    }
  }

  marked.push_back(store);

  while (!q.empty()) {
    Instruction *v = q.front();
    q.pop();

    std::for_each(marked.begin(), marked.end(),
                  [](Value *v) { LLVM_DEBUG(errs() << "mark: " << *v << "\n"); });

    // Check if *v is only used in instructions already marked
    bool all_marked = std::all_of(std::begin(v->users()), std::end(v->users()), [&v, &marked](Value *user) {
      if (cast<Instruction>(user)->getParent() != v->getParent())
        return false;
      return find(marked, user) != marked.end();
    });

    if (!all_marked) {
      LLVM_DEBUG(dbgs() << "-> Ignoring: " << *v << "\n");
      continue;
    }

    // Insert v in the list of marked values and its operands in the queue
    marked.push_back(v);

    if (User *u = dyn_cast<User>(v)) {
      for (Value *op : u->operands()) {
        if (Instruction *inst = dyn_cast<Instruction>(op)) {
          // restrict ourselves to instructions on the same basic block
          if (v->getParent() != inst->getParent()) {
            LLVM_DEBUG(dbgs() << "-> not in the same BB: " << *inst << "\n");
            continue;
          }

          if (isa<PHINode>(inst))
            continue;

          q.push(inst);
        }
      }
    }
  }

  return marked;
}

void move_marked_to_basic_block(llvm::SmallVector<Instruction *, 10> &marked, Instruction *br) {
  for (Instruction *inst : reverse(marked)) {
    inst->moveBefore(br);
  }
}

void move_from_prev_to_then(BasicBlock *BBPrev, BasicBlock *BBThen) {
  llvm::SmallVector<Instruction *, 10> list;

  for (BasicBlock::reverse_iterator b = BBPrev->rbegin(), e = BBPrev->rend(); b != e; ++b) {
    Instruction *I = &*b;

    if (isa<PHINode>(I) || isa<BranchInst>(I))
      continue;

    if (std::begin(I->users()) == std::end(I->users()))
      continue;

    // Move I from BBPrev to BBThen iff all users of I are in BBThen
    //
    // Def 1.
    //  Program P is in SSA form. Therefore, I dominates all its users
    // Def 2.
    //  We are iterating from the end of BBPrev to the beginning. Thus, this
    //  gives us the guarantee that all users of I living in the same BB were
    //  previously visited.

    bool can_move_I = std::all_of(std::begin(I->users()), std::end(I->users()), [&BBThen](User *U) {
      BasicBlock *parent = dyn_cast<Instruction>(U)->getParent();
      return (parent == BBThen);
    });

    if (can_move_I) {
      LLVM_DEBUG(dbgs() << "[BBPrev -> BBThen] " << *I << "\n");
      --b;
      I->moveBefore(BBThen->getFirstNonPHI());
    }
  }
}

void insert_if(StoreInst *store, Value *v, Value *constant) {
  IRBuilder<> Builder(store);

  Value *cmp;

  errs() << "[" << store->getFunction()->getName() << "]: "
         << "inserting if on: " << *v << " with constant: " << *constant << "\n";

  if (v->getType()->isFloatingPointTy()) {
    cmp = Builder.CreateFCmpONE(v, constant);
  } else {
    cmp = Builder.CreateICmpNE(v, constant);
  }

  Instruction *br =
      llvm::SplitBlockAndInsertIfThen(cmp, dyn_cast<Instruction>(cmp)->getNextNode(), false);

  BasicBlock *BBThen = br->getParent();
  BasicBlock *BBPrev = BBThen->getSinglePredecessor();
  BasicBlock *BBEnd = BBThen->getSingleSuccessor();

  // cast<BranchInst>(BBPrev->getTerminator())->swapSuccessors();

  store->moveBefore(br);

  llvm::SmallVector<Instruction *, 10> marked = mark_instructions_to_be_moved(store);

  for_each(marked, [](Instruction *inst) { LLVM_DEBUG(dbgs() << " Marked: " << *inst << "\n"); });

  move_marked_to_basic_block(marked, br);

  move_from_prev_to_then(BBPrev, BBThen);
  // add_dump_msg(BBThen, "BBThen\n");
  // add_dump_msg(BBEnd, "BBEnd\n");
}

void insert_on_store(Function *F, ReachableNodes &rn) {
  StoreInst *store = rn.get_store();
  LoadInst *load = rn.get_load();
  Instruction *arith = rn.get_arith_inst();
  // @load = Load *ptr
  // @arith = @load op @other
  // Store @arith, *ptr
  // the store is silent if @arith == @load
  insert_if(store, arith, load);
}

void silent_store_elimination(Function *F, std::vector<ReachableNodes> &reachables) {
  for (ReachableNodes &rn : reachables) {
    insert_on_store(F, rn);
  }
}

void load_elimination(Function *F, StoreInst *store, NodeSet &s) {
  for (auto it = s.begin(); it != s.end(); it++) {
    phoenix::Node *node = *it;
    Value *value = node->getValue();
    Value *constant = node->getConstant();
    insert_if(store, value, constant);
    break;
  }
}

void load_elimination(Function *F, std::vector<ReachableNodes> &reachables) {
  for (ReachableNodes &r : reachables) {
    NodeSet nodes = r.get_nodeset();
    load_elimination(F, r.get_store(), nodes);
  }
}

// Experimental EAE path for a loop-carried accumulator. It keeps the update in
// SSA form and guards only the reduction contribution. Floating-point use
// assumes the same ring-like input semantics as EAE (no NaN/Inf or
// signed-zero-sensitive cases).
bool loop_carried_accumulator_eae(Function &F, LoopInfo *LI, DominatorTree *DT) {
  if (!LI || !DT)
    return false;

  for (BasicBlock &Header : F) {
    Loop *L = LI->getLoopFor(&Header);
    if (!L || L->getHeader() != &Header || !L->getLoopPreheader())
      continue;

    BasicBlock *Latch = L->getLoopLatch();
    if (!Latch)
      continue;

    for (PHINode &Accumulator : Header.phis()) {
      if (Accumulator.getNumIncomingValues() != 2)
        continue;

      int BackedgeIndex = Accumulator.getBasicBlockIndex(Latch);
      if (BackedgeIndex < 0)
        continue;

      auto *Update = dyn_cast<BinaryOperator>(Accumulator.getIncomingValue(BackedgeIndex));
      if (!Update || Update->getParent() != Latch)
        continue;
      bool IsSubtraction = Update->getOpcode() == Instruction::FSub ||
                           Update->getOpcode() == Instruction::Sub;
      bool IsAddition = Update->getOpcode() == Instruction::FAdd ||
                        Update->getOpcode() == Instruction::Add;
      if (!IsAddition && !IsSubtraction)
        continue;

      Value *Contribution = nullptr;
      if (Update->getOperand(0) == &Accumulator)
        Contribution = Update->getOperand(1);
      else if (!IsSubtraction && Update->getOperand(1) == &Accumulator)
        Contribution = Update->getOperand(0);
      if (!Contribution)
        continue;

      auto *Product = dyn_cast<BinaryOperator>(Contribution);
      if (!Product || (Product->getOpcode() != Instruction::FMul &&
                       Product->getOpcode() != Instruction::Mul) ||
          Product->getParent() != Latch)
        continue;

      auto *LeftLoad = dyn_cast<LoadInst>(Product->getOperand(0));
      auto *RightLoad = dyn_cast<LoadInst>(Product->getOperand(1));
      if (!LeftLoad || !RightLoad || LeftLoad->getParent() != Latch ||
          RightLoad->getParent() != Latch || LeftLoad->isVolatile() ||
          LeftLoad->isAtomic() || RightLoad->isVolatile() || RightLoad->isAtomic())
        continue;

      Value *LeftValue = Product->getOperand(0);
      Value *RightValue = Product->getOperand(1);
      Value *GuardValue = nullptr;
      Instruction *SplitPoint = Product;
      switch (AccumulatorEAEGuardChoice) {
      case GuardOperandA:
        GuardValue = LeftValue;
        if (LeftLoad->comesBefore(RightLoad))
          SplitPoint = RightLoad;
        break;
      case GuardOperandB:
        GuardValue = RightValue;
        if (RightLoad->comesBefore(LeftLoad))
          SplitPoint = LeftLoad;
        break;
      case GuardEitherOperand:
        GuardValue = LeftValue;
        break;
      }

      Instruction *AfterUpdate = Update->getNextNode();
      if (!AfterUpdate ||
          (!LeftValue->getType()->isFloatingPointTy() &&
           !LeftValue->getType()->isIntegerTy()) ||
          (!RightValue->getType()->isFloatingPointTy() &&
           !RightValue->getType()->isIntegerTy()))
        continue;

      SmallVector<Instruction *, 8> MovedInstructions;
      bool FoundUpdate = false;
      for (Instruction *I = SplitPoint; I; I = I->getNextNode()) {
        MovedInstructions.push_back(I);
        if (I == Update) {
          FoundUpdate = true;
          break;
        }
      }
      if (!FoundUpdate)
        continue;

      auto IsMoved = [&MovedInstructions](Value *V) {
        for (Instruction *I : MovedInstructions)
          if (I == V)
            return true;
        return false;
      };
      bool SafeToSkipSlice = true;
      for (Instruction *I : MovedInstructions) {
        if (I != Update && I->mayHaveSideEffects()) {
          SafeToSkipSlice = false;
          break;
        }
        if (I == Update)
          continue;
        for (User *U : I->users()) {
          if (!IsMoved(U)) {
            SafeToSkipSlice = false;
            break;
          }
        }
        if (!SafeToSkipSlice)
          break;
      }
      if (!SafeToSkipSlice)
        continue;

      bool HasAccumulatorUse = false;
      bool SupportedUses = true;
      for (User *U : Update->users()) {
        if (U == &Accumulator) {
          HasAccumulatorUse = true;
          continue;
        }
        auto *Store = dyn_cast<StoreInst>(U);
        if (!Store || Store->getValueOperand() != Update ||
            (L->contains(Store->getParent()) &&
             (Store->getParent() != Latch || !Update->comesBefore(Store)))) {
          SupportedUses = false;
          break;
        }
      }
      if (!HasAccumulatorUse || !SupportedUses)
        continue;

      BasicBlock *Compute = SplitBlock(Latch, SplitPoint, DT, LI);
      BasicBlock *Continue = SplitBlock(Compute, AfterUpdate, DT, LI);
      BasicBlock *Skip = BasicBlock::Create(F.getContext(), "eae.acc.skip", &F, Continue);
      L->addBasicBlockToLoop(Skip, *LI);

      auto *OldBranch = cast<BranchInst>(Latch->getTerminator());
      assert(OldBranch->isUnconditional() && OldBranch->getSuccessor(0) == Compute);
      IRBuilder<> GuardBuilder(OldBranch);
      auto IsNonZero = [&GuardBuilder](Value *V) -> Value * {
        if (V->getType()->isFloatingPointTy())
          return GuardBuilder.CreateFCmpONE(
              V, ConstantFP::get(V->getType(), 0.0), "eae.nonzero");
        return GuardBuilder.CreateICmpNE(
            V, ConstantInt::get(V->getType(), 0), "eae.nonzero");
      };
      Value *ShouldCompute = IsNonZero(GuardValue);
      if (AccumulatorEAEGuardChoice == GuardEitherOperand)
        ShouldCompute = GuardBuilder.CreateAnd(
            IsNonZero(LeftValue), IsNonZero(RightValue), "eae.both.nonzero");

      OldBranch->eraseFromParent();
      IRBuilder<> BranchBuilder(Latch);
      BranchBuilder.CreateCondBr(ShouldCompute, Compute, Skip);
      IRBuilder<> SkipBuilder(Skip);
      SkipBuilder.CreateBr(Continue);
      DT->insertEdge(Latch, Skip);
      DT->insertEdge(Skip, Continue);

      PHINode *NextAccumulator = PHINode::Create(
          Accumulator.getType(), 2, "eae.acc.next", Continue->getFirstNonPHI());
      for (unsigned I = 0; I < Accumulator.getNumIncomingValues(); ++I) {
        if (Accumulator.getIncomingValue(I) == Update) {
          Accumulator.setIncomingValue(I, NextAccumulator);
          break;
        }
      }

      SmallVector<Use *, 4> UpdateUses;
      for (Use &U : Update->uses())
        UpdateUses.push_back(&U);
      for (Use *U : UpdateUses) {
        if (U->getUser() == NextAccumulator)
          continue;
        auto *UseInst = dyn_cast<Instruction>(U->getUser());
        if (U->getUser() == &Accumulator || (UseInst && UseInst->getParent() != Compute))
          U->set(NextAccumulator);
      }

      NextAccumulator->addIncoming(Update, Compute);
      NextAccumulator->addIncoming(&Accumulator, Skip);
      return true;
    }
  }

  return false;
}

};  // end namespace phoenix
