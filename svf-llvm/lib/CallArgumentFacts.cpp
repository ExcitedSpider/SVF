#include "SVF-LLVM/CallArgumentFacts.h"
#include "SVF-LLVM/LLVMModule.h"
#include "SVF-LLVM/LLVMUtil.h"
#include "Graphs/PAG.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/IR/DebugInfo.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/IntrinsicInst.h"

namespace SVF
{
namespace
{
std::string immutableBytes(const llvm::GlobalVariable* global, unsigned elementBytes)
{
    if (!global || !global->isConstant() || !global->hasLocalLinkage() ||
        global->isThreadLocal() || !global->hasDefinitiveInitializer()) return {};
    const auto* array = llvm::dyn_cast<llvm::ArrayType>(global->getValueType());
    if (!array || !array->getElementType()->isIntegerTy(8 * elementBytes) ||
        global->getDataLayout().getTypeAllocSize(array->getElementType()) != elementBytes)
        return {};
    if (global->getAlign() &&
        *global->getAlign() < global->getDataLayout().getABITypeAlign(array->getElementType()))
        return {};
    const auto* initializer = global->getInitializer();
    if (const auto* data = llvm::dyn_cast<llvm::ConstantDataArray>(initializer))
        return data->getRawDataValues().str();
    if (llvm::isa<llvm::ConstantAggregateZero>(initializer))
    {
        if (array->getNumElements() > std::string().max_size() / elementBytes) return {};
        return std::string(array->getNumElements() * elementBytes, '\0');
    }
    return {};
}
}

std::vector<std::pair<const BaseObjVar*, std::string>> immutableObjectBytes(unsigned elementBytes)
{
    std::vector<std::pair<const BaseObjVar*, std::string>> objects;
    if (elementBytes != 1 && elementBytes != 2 && elementBytes != 4 && elementBytes != 8)
        return objects;
    auto* modules = LLVMModuleSet::getLLVMModuleSet();
    auto* pag = PAG::getPAG();
    for (const auto& symbol : modules->objSyms())
    {
        if (symbol.second == pag->constantSymID() || !pag->hasGNode(symbol.second))
            continue;
        const auto* object = pag->getBaseObjVar(symbol.second);
        if (!object) continue;
        auto bytes = immutableBytes(llvm::dyn_cast<llvm::GlobalVariable>(symbol.first), elementBytes);
        if (!bytes.empty())
            objects.emplace_back(object, std::move(bytes));
    }
    return objects;
}
}

namespace SVF::CallArgumentFacts
{
namespace
{
const llvm::CallBase* instruction(const CallICFGNode* node)
{
    auto* modules = LLVMModuleSet::getLLVMModuleSet();
    return node && modules->hasLLVMValue(node)
        ? llvm::dyn_cast<llvm::CallBase>(modules->getLLVMValue(node)) : nullptr;
}

const llvm::Value* argument(const CallICFGNode* node, unsigned index)
{
    const auto* call = instruction(node);
    return call && index < call->arg_size() ? call->getArgOperand(index) : nullptr;
}

const llvm::GlobalVariable* externalPointer(const llvm::Value* value)
{
    const auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
    if (!load || !load->isSimple() || !load->getType()->isPointerTy()) return nullptr;
    const auto* global = llvm::dyn_cast<llvm::GlobalVariable>(load->getPointerOperand());
    return global && global->isDeclaration() && global->hasExternalLinkage() &&
           !global->isThreadLocal() && global->getValueType()->isPointerTy() ? global : nullptr;
}

// At -O0 a local pointer alias has a stack slot with one initializing store.
// Accept the reaching definition only if the slot never escapes and the
// store precedes the load in the same block.
const llvm::AllocaInst* localObject(const llvm::Value* value)
{
    if (auto* obj = llvm::dyn_cast_or_null<llvm::AllocaInst>(value)) return obj;
    const auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
    if (!load || !load->isSimple() || !load->getType()->isPointerTy()) return nullptr;
    const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
    if (!slot) return nullptr;
    const llvm::StoreInst* definition = nullptr;
    for (const auto* user : slot->users())
    {
        if (const auto* read = llvm::dyn_cast<llvm::LoadInst>(user))
        {
            if (read->isSimple()) continue;
        }
        const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
        if (!store || !store->isSimple() || store->getPointerOperand() != slot ||
            store->getValueOperand() == slot || definition) return nullptr;
        definition = store;
    }
    if (!definition || definition->getParent() != load->getParent() ||
        !definition->comesBefore(load)) return nullptr;
    return llvm::dyn_cast<llvm::AllocaInst>(definition->getValueOperand());
}
}

std::string constantString(const CallICFGNode* node, unsigned index)
{
    auto bytes = immutableBytes(llvm::dyn_cast_or_null<llvm::GlobalVariable>(argument(node, index)), 1);
    auto end = bytes.find('\0');
    return end == std::string::npos ? std::string{} : bytes.substr(0, end + 1);
}

std::string declaredInteger(const CallICFGNode* node, unsigned index)
{
#if LLVM_VERSION_MAJOR >= 22
    const auto* obj = localObject(argument(node, index));
    if (!obj || !obj->isStaticAlloca() || obj->isArrayAllocation() ||
        !obj->getAllocatedType()->isIntegerTy()) return {};
    const auto* sub = obj->getFunction()->getSubprogram();
    const auto* unit = sub ? sub->getUnit() : nullptr;
    if (!unit || unit->isOptimized() || !unit->getProducer().contains("clang version")) return {};
    const auto language = unit->getSourceLanguage();
    if (language.hasVersionedName() ||
        !llvm::dwarf::isC(static_cast<llvm::dwarf::SourceLanguage>(language.getName()))) return {};
    auto records = llvm::findDVRDeclares(const_cast<llvm::AllocaInst*>(obj));
    if (records.size() != 1) return {};
    const auto* record = records.front();
    if (!record->isAddressOfVariable() || record->getNumVariableLocationOps() != 1 ||
        record->getAddress() != obj || record->getDebugLoc().getInlinedAt() ||
        record->getExpression()->getNumElements() != 0 ||
        record->getVariable()->getScope()->getSubprogram() != sub) return {};
    const llvm::DIType* type = record->getVariable()->getType();
    llvm::SmallPtrSet<const llvm::DIType*, 4> visited;
    while (const auto* derived = llvm::dyn_cast_or_null<llvm::DIDerivedType>(type))
    {
        if (derived->getTag() != llvm::dwarf::DW_TAG_typedef || !visited.insert(derived).second)
            return {};
        type = derived->getBaseType();
    }
    const auto* basic = llvm::dyn_cast_or_null<llvm::DIBasicType>(type);
    if (!basic || basic->getSizeInBits() != obj->getAllocatedType()->getIntegerBitWidth()) return {};
    switch (basic->getEncoding())
    {
    case llvm::dwarf::DW_ATE_signed: case llvm::dwarf::DW_ATE_unsigned:
    case llvm::dwarf::DW_ATE_signed_char: case llvm::dwarf::DW_ATE_unsigned_char:
        return basic->getName().str();
    default: return {};
    }
#else
    return {};
#endif
}

std::string loadedExternalPointer(const CallICFGNode* node, unsigned index)
{
    const auto* global = externalPointer(argument(node, index));
    return global ? global->getName().str() : std::string{};
}

const BaseObjVar* localArgumentObject(const CallICFGNode* node, unsigned index)
{
    const auto* obj = localObject(argument(node, index));
    if (!obj || !obj->isStaticAlloca() || obj->isArrayAllocation()) return nullptr;
    const auto& objects = LLVMModuleSet::getLLVMModuleSet()->objSyms();
    const auto found = objects.find(obj);
    return found == objects.end() ? nullptr : PAG::getPAG()->getBaseObjVar(found->second);
}

unsigned variadicPointerPrefix(const CallICFGNode* node)
{
    const auto* call = instruction(node);
    const auto* fn = call ? call->getCalledFunction() : nullptr;
    if (!fn || !fn->isDeclaration() || !fn->hasExternalLinkage() || !fn->isVarArg() ||
        fn->getCallingConv() != llvm::CallingConv::C || call->getCallingConv() != llvm::CallingConv::C ||
        call->getFunctionType() != fn->getFunctionType() || !fn->getReturnType()->isIntegerTy(32))
        return 0;
    for (const auto& param : fn->args())
        if (!param.getType()->isPointerTy()) return 0;
    return fn->arg_size();
}

const BaseObjVar* privateArgumentObject(const CallICFGNode* node, unsigned index)
{
    const auto* obj = llvm::dyn_cast_or_null<llvm::AllocaInst>(argument(node, index));
    if (!obj || !obj->getAllocatedType()->isIntegerTy()) return nullptr;
    for (const auto* user : obj->users())
    {
        if (user == instruction(node)) continue;
        if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(user))
        {
            if (load->isSimple()) continue;
        }
        if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
        {
            if (store->isSimple() && store->getPointerOperand() == obj && store->getValueOperand() != obj)
                continue;
        }
        return nullptr;
    }
    return localArgumentObject(node, index);
}

std::string targetTriple(const CallICFGNode* node)
{
    const auto* call = instruction(node);
    if (!call) return {};
    return LLVMUtil::getTargetTriple(call->getModule()).str();
}

unsigned wideCharacterBytes(const CallICFGNode* node)
{
    const auto* call = instruction(node);
    if (!call) return 0;
    const auto* module = call->getModule();
    return llvm::TargetLibraryInfoImpl(LLVMUtil::getTargetTriple(module)).getWCharSize(*module);
}

bool localEntryContext(const CallICFGNode* node, std::string& otherCallee, unsigned& otherArity,
                       bool& mayRepeat)
{
    const auto* call = instruction(node);
    if (!call) return false;
    const auto* fn = call->getFunction();
    if (fn->getName() != "main" || !fn->hasExternalLinkage() || !fn->use_empty()) return false;
    for (const auto& module : LLVMModuleSet::getLLVMModuleSet()->getLLVMModules())
    {
        if (module.get().getNamedGlobal("llvm.global_ctors")) return false;
        const auto* entry = module.get().getFunction("main");
        if (entry && entry != fn) return false;
    }
    otherCallee.clear();
    otherArity = 0;
    mayRepeat = false;
    llvm::SmallPtrSet<const llvm::BasicBlock*, 16> visited;
    llvm::SmallVector<const llvm::BasicBlock*, 16> pending;
    pending.append(llvm::succ_begin(call->getParent()), llvm::succ_end(call->getParent()));
    while (!pending.empty())
    {
        const auto* next = pending.pop_back_val();
        if (next == call->getParent()) { mayRepeat = true; break; }
        if (visited.insert(next).second)
            pending.append(llvm::succ_begin(next), llvm::succ_end(next));
    }
    for (const auto& block : *fn)
        for (const auto& inst : block)
        {
            if (&inst == call) continue;
            if (const auto* read = llvm::dyn_cast<llvm::LoadInst>(&inst))
            {
                if (read->isSimple() && localObject(read->getPointerOperand())) continue;
                if (externalPointer(read) && read->hasOneUse() &&
                    llvm::isa<llvm::CallBase>(*read->user_begin())) continue;
                return false;
            }
            if (const auto* write = llvm::dyn_cast<llvm::StoreInst>(&inst))
            {
                if (write->isSimple() && localObject(write->getPointerOperand())) continue;
                return false;
            }
            if (const auto* other = llvm::dyn_cast<llvm::CallBase>(&inst))
            {
                if (llvm::isa<llvm::DbgInfoIntrinsic>(other)) continue;
                const auto* callee = other->getCalledFunction();
                if (!callee || !callee->isDeclaration()) return false;
                if (callee == call->getCalledFunction() && other->arg_size() == call->arg_size() &&
                    other->getFunctionType() == call->getFunctionType())
                {
                    for (unsigned i = 0; i < call->arg_size(); ++i)
                    {
                        const auto* a = call->getArgOperand(i);
                        const auto* b = other->getArgOperand(i);
                        if (a == b || (localObject(a) && localObject(b))) continue;
                        if (externalPointer(a) && externalPointer(a) == externalPointer(b)) continue;
                        return false;
                    }
                    mayRepeat = true;
                    continue;
                }
                if (!callee->getReturnType()->isVoidTy()) return false;
                if (callee->isVarArg() || other->getFunctionType() != callee->getFunctionType()) return false;
                for (const auto& arg : other->args())
                    if (!arg->getType()->isIntegerTy()) return false;
                if (!otherCallee.empty() && (otherCallee != callee->getName() || otherArity != other->arg_size()))
                    return false;
                otherCallee = callee->getName().str();
                otherArity = other->arg_size();
            }
            else if (inst.mayReadOrWriteMemory()) return false;
        }
    return true;
}
}
