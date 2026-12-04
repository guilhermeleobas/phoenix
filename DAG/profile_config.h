#pragma once

#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"

namespace phoenix {

// Number of dynamic samples collected by the profiling-based optimizations.
constexpr unsigned ProfileSampleCount = 1000;

// Minimum percentage of sampled stores that must be silent to select EAE.
constexpr unsigned SilentSampleThresholdPercent = 50;
static_assert(SilentSampleThresholdPercent <= 100,
              "silent-sample threshold must be between 0 and 100");

inline llvm::Value *meets_silent_sample_threshold(llvm::IRBuilder<> &Builder,
                                                   llvm::Value *silent_count,
                                                   llvm::Value *sample_count) {
  auto *I32Ty = llvm::Type::getInt32Ty(Builder.getContext());
  auto *zero = llvm::ConstantInt::get(I32Ty, 0);
  auto *hundred = llvm::ConstantInt::get(I32Ty, 100);
  auto *threshold =
      llvm::ConstantInt::get(I32Ty, SilentSampleThresholdPercent);

  llvm::Value *scaled_silent = Builder.CreateMul(silent_count, hundred);
  llvm::Value *scaled_total = Builder.CreateMul(sample_count, threshold);
  llvm::Value *has_samples = Builder.CreateICmpUGT(sample_count, zero);
  llvm::Value *meets_threshold = Builder.CreateICmpUGE(scaled_silent, scaled_total);
  return Builder.CreateAnd(has_samples, meets_threshold);
}

} // namespace phoenix
