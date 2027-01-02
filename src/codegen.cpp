// src/codegen.cpp  -  AST to LLVM IR to executable
#include "codegen.hpp"

#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <set>
#include <unordered_map>

#include <llvm/Config/llvm-config.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Host.h>

namespace {

using llvm::BasicBlock;
using llvm::Value;

class CodeGen {
public:
    llvm::LLVMContext context;
    llvm::Module module{"axms", context};

    void generate(const Program& program) {
        // declare every task first so calls can point forward
        for (const Task& task : program.tasks) {
            signatures[task.name] = &task;
            std::vector<llvm::Type*> params;
            for (const Param& p : task.params) params.push_back(typeOf(p.type));
            auto* signature =
                llvm::FunctionType::get(typeOf(task.returnType), params, false);
            tasks[task.name] = llvm::Function::Create(
                signature, llvm::Function::InternalLinkage, "axm_" + task.name, module);
        }

        for (const auto& s : program.statements) {
            if (!s->global) continue;
            llvm::Type* type = typeOf(s->type);
            auto* slot = new llvm::GlobalVariable(
                module, type, false, llvm::GlobalValue::InternalLinkage,
                llvm::Constant::getNullValue(type), "const_" + s->name);
            globals[s->name] = {slot, s->type};
        }

        for (const Task& task : program.tasks) {
            startFunction(tasks[task.name]);
            returnType = task.returnType;
            size_t i = 0;
            for (llvm::Argument& arg : function->args()) {
                const Param& p = task.params[i++];
                auto* slot = newSlot(arg.getType(), p.name);
                builder.CreateStore(&arg, slot);
                scopes.back()[p.name] = {slot, p.type};
            }
            Value* deep = runtime("axms_enter", builder.getInt32Ty(), {});
            failIf(builder.CreateICmpNE(deep, builder.getInt32(0)), task.line,
                   "CUE '" + task.name + "' went too deep, check that its recursion ends");
            for (const auto& s : task.body) statement(*s);
            if (!terminated()) {
                // the checker guarantees a value-returning task never gets here
                if (task.returnType == Type::Void) {
                    freeFrom(0);
                    leave();
                    builder.CreateRetVoid();
                } else {
                    builder.CreateUnreachable();
                }
            }
        }

        // top-level statements become main()
        auto* mainType = llvm::FunctionType::get(
            builder.getInt32Ty(), {builder.getInt32Ty(), builder.getPtrTy()}, false);
        startFunction(llvm::Function::Create(
            mainType, llvm::Function::ExternalLinkage, "main", module));
        inMain = true;
        callRuntime("axms_start", {});
        // global constants get their value before anything can call a CUE
        for (const auto& s : program.statements)
            if (s->global) {
                Value* value = owned(*s->expr, s->type);
                builder.CreateStore(value, globals.at(s->name).slot);
            }
        for (const auto& s : program.statements)
            if (!s->global) statement(*s);
        if (!terminated()) {
            // CUE main runs after the top-level statements; its result is the exit code
            Value* code = builder.getInt32(0);
            const auto entry = tasks.find("main");
            if (entry != tasks.end()) {
                llvm::Function* start = builder.GetInsertBlock()->getParent();
                Value* args = runtime("axms_args", builder.getPtrTy(),
                                      {start->getArg(0), start->getArg(1)});
                Value* result = builder.CreateCall(entry->second, {args});
                check();
                code = builder.CreateTrunc(result, builder.getInt32Ty());
            }
            freeFrom(0);
            for (const auto& variable : globals) freeVariable(variable.second);
            builder.CreateRet(code);
        }

        std::string problems;
        llvm::raw_string_ostream stream(problems);
        if (llvm::verifyModule(module, &stream))
            throw std::runtime_error("internal compiler error: " + stream.str());
    }

private:
    llvm::IRBuilder<> builder{context};
    llvm::Function* function = nullptr;
    bool inMain = false;
    std::unordered_map<std::string, llvm::Function*> tasks;
    std::unordered_map<std::string, const Task*> signatures;
    std::unordered_map<std::string, Value*> texts;  // constant strings
    struct Variable { Value* slot; Type type; };
    std::unordered_map<std::string, Variable> globals;
    std::vector<std::unordered_map<std::string, Variable>> scopes;
    Type returnType;
    // depth: the scopes that BREAK and CONTINUE leave start here
    struct Loop { BasicBlock* next; BasicBlock* end; size_t depth; };
    std::vector<Loop> loops;
    struct Handler { BasicBlock* block; size_t depth; };
    std::vector<Handler> handlers;  // the ATTEMPTs around the current code
    // heap values that exist but have no owner yet: an error must free them
    std::vector<std::pair<Value*, Type>> pending;

    llvm::Type* typeOf(const Type& type) {
        // a nullable value is {has a value, value}
        if (type.nullable)
            return llvm::StructType::get(context,
                                         {builder.getInt1Ty(), typeOf(type.notNull())});
        if (isInteger(type)) return builder.getIntNTy(bitsOf(type));
        if (type.isTuple()) {
            std::vector<llvm::Type*> parts;
            for (const Type& part : *type.parts) parts.push_back(typeOf(part));
            return llvm::StructType::get(context, parts);
        }
        switch (type.kind) {
            case Type::Float32: return builder.getFloatTy();
            case Type::Float64: return builder.getDoubleTy();
            case Type::Bool: return builder.getInt1Ty();
            case Type::Char: return builder.getInt8Ty();
            case Type::Enum: return builder.getInt32Ty();
            case Type::Str:
            case Type::List:
            case Type::Dict: return builder.getPtrTy();
            default: return builder.getVoidTy();
        }
    }

    // how the runtime reads a value stored inside a LIST or DICT
    static std::string describe(const Type& type) {
        if (type.nullable) return "?" + describe(type.notNull());
        if (type.isList()) return "L" + describe(type.element());
        if (type.isDict()) return "D" + describe(type.keyType()) + describe(type.element());
        if (isInteger(type)) {
            const int index = bitsOf(type) == 8 ? 0 : bitsOf(type) == 16 ? 1
                              : bitsOf(type) == 32 ? 2 : 3;
            return std::string(1, (isSigned(type) ? "1248" : "BHIQ")[index]);
        }
        if (type == Type::Float32) return "f";
        if (type == Type::Float64) return "d";
        if (type == Type::Bool) return "b";
        if (type == Type::Char) return "c";
        if (type.isEnum()) {  // E, then number:name pairs: E0:RED,5:GREEN
            std::string names = "E";
            const EnumInfo& info = *type.enumeration;
            for (size_t i = 0; i < info.members.size(); ++i)
                names += (i ? "," : "") + std::to_string(info.values[i]) + ":" + info.members[i];
            return names;
        }
        return "s";
    }

    Value* constantText(const std::string& text) {
        Value*& value = texts[text];
        if (!value) value = builder.CreateGlobalStringPtr(text);
        return value;
    }

    void startFunction(llvm::Function* f) {
        function = f;
        scopes.assign(1, {});
        builder.SetInsertPoint(newBlock("entry"));
    }

    BasicBlock* newBlock(const char* name) {
        return BasicBlock::Create(context, name, function);
    }

    bool terminated() { return builder.GetInsertBlock()->getTerminator() != nullptr; }

    // all variables live in the entry block, so loops do not grow the stack
    llvm::AllocaInst* newSlot(llvm::Type* type, const std::string& name) {
        BasicBlock& entry = function->getEntryBlock();
        llvm::IRBuilder<> top(&entry, entry.begin());
        return top.CreateAlloca(type, nullptr, name);
    }

    bool globalsOnly = false;  // while a parameter default is evaluated

    Variable find(const std::string& name) {
        if (globalsOnly) return globals.at(name);
        for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
            const auto it = scope->find(name);
            if (it != scope->end()) return it->second;
        }
        const auto global = globals.find(name);
        if (global != globals.end()) return global->second;
        throw std::runtime_error("internal compiler error: unknown " + name);
    }

    Value* load(const Variable& v) {
        return builder.CreateLoad(typeOf(v.type), v.slot);
    }

    Value* runtime(const std::string& name, llvm::Type* result,
                   const std::vector<Value*>& args) {
        std::vector<llvm::Type*> types;
        for (Value* a : args) types.push_back(a->getType());
        auto* type = llvm::FunctionType::get(result, types, false);
        return builder.CreateCall(module.getOrInsertFunction(name, type), args);
    }

    void callRuntime(const std::string& name, const std::vector<Value*>& args) {
        runtime(name, builder.getVoidTy(), args);
    }

    // ---------- ownership and NULL ----------
    static std::string heapName(const Type& type) {
        return type.isList() ? "axms_list" : type.isDict() ? "axms_dict" : "axms_str";
    }

    Value* pointerOf(Value* value, const Type& type) {
        return type.nullable ? builder.CreateExtractValue(value, 1) : value;
    }

    // frees a value that nothing will keep (does nothing for other types)
    void release(Value* value, const Type& type) {
        if (type.managed())
            callRuntime(heapName(type) + "_free", {pointerOf(value, type)});
    }

    // a new copy that the receiver owns (the value itself for plain types)
    Value* clone(Value* value, const Type& type) {
        if (!type.managed()) return value;
        Value* copy = runtime(heapName(type) + "_copy", builder.getPtrTy(),
                              {pointerOf(value, type)});
        return type.nullable ? builder.CreateInsertValue(value, copy, 1) : copy;
    }

    void hold(Value* value, const Type& type) {
        if (type.managed()) pending.push_back({value, type});
    }

    void unhold(Value* value) {
        for (size_t i = pending.size(); i-- > 0;)
            if (pending[i].first == value) {
                pending.erase(pending.begin() + i);
                return;
            }
    }

    // a new heap value that someone must free: anything but a variable or literal text
    static bool temporary(const Expr& e) {
        // a SHARED variable is copied: a CUE could replace it while it is in use
        return e.type.managed() && (e.kind != Expr::Kind::Name || e.shared) &&
               e.kind != Expr::Kind::Str && e.kind != Expr::Kind::Null;
    }

    // for values that were only looked at
    void discard(const Expr& e, Value* value) {
        if (!temporary(e)) return;
        unhold(value);
        release(value, e.type);
    }

    // a value to be stored, passed, or returned as 'target'.
    // The caller must hold() it if anything can fail before it is stored.
    Value* owned(const Expr& e, const Type& target) {
        Value* value = expression(e);
        if (temporary(e))
            unhold(value);
        else if (e.kind != Expr::Kind::Null)
            value = clone(value, e.type);
        if (target.nullable && !e.type.nullable) value = wrap(value, target);
        return value;
    }

    // a value as a nullable that holds it
    Value* wrap(Value* value, const Type& target) {
        Value* wrapped = llvm::Constant::getNullValue(typeOf(target));
        wrapped = builder.CreateInsertValue(wrapped, builder.getInt1(true), 0);
        return builder.CreateInsertValue(wrapped, value, 1);
    }

    // RETURN a, b: all of them are built before anything is freed
    Value* several(const Stmt& s) {
        const std::vector<Type>& parts = *returnType.parts;
        std::vector<Value*> values;
        for (size_t i = 0; i < parts.size(); ++i) {
            values.push_back(owned(i ? *s.values[i - 1] : *s.expr, parts[i]));
            hold(values.back(), parts[i]);  // a later one may fail
        }
        Value* result = llvm::Constant::getNullValue(typeOf(returnType));
        for (unsigned i = 0; i < values.size(); ++i) {
            unhold(values[i]);
            result = builder.CreateInsertValue(result, values[i], i);
        }
        return result;
    }

    // frees what every scope from 'depth' inwards owns
    void freeFrom(size_t depth) {
        for (size_t i = depth; i < scopes.size(); ++i)
            for (const auto& entry : scopes[i]) freeVariable(entry.second);
    }

    void freeVariable(const Variable& v) {
        if (v.type.managed()) release(load(v), v.type);
    }

    void leave() { callRuntime("axms_leave", {}); }

    // ---------- errors ----------
    // leave for the nearest OTHERWISE, or for the caller; frees on the way
    void raise() {
        for (const auto& value : pending) release(value.first, value.second);
        freeFrom(handlers.empty() ? 0 : handlers.back().depth);
        if (!handlers.empty()) {
            builder.CreateBr(handlers.back().block);
        } else if (inMain) {
            callRuntime("axms_uncaught", {});
            builder.CreateUnreachable();
        } else if (returnType == Type::Void) {
            leave();
            builder.CreateRetVoid();
        } else {
            leave();
            builder.CreateRet(llvm::Constant::getNullValue(typeOf(returnType)));
        }
    }

    // after anything that can fail
    void check() {
        Value* flag = builder.CreateLoad(
            builder.getInt32Ty(),
            module.getOrInsertGlobal("axms_error_flag", builder.getInt32Ty()));
        BasicBlock* error = newBlock("error");
        BasicBlock* ok = newBlock("ok");
        builder.CreateCondBr(builder.CreateICmpNE(flag, builder.getInt32(0)), error, ok);
        builder.SetInsertPoint(error);
        raise();
        builder.SetInsertPoint(ok);
    }

    // raise an error with a message when 'bad' is true
    void failIf(Value* bad, int line, const std::string& message) {
        BasicBlock* error = newBlock("error");
        BasicBlock* ok = newBlock("ok");
        builder.CreateCondBr(bad, error, ok);
        builder.SetInsertPoint(error);
        callRuntime("axms_fail", {builder.getInt32(line), constantText(message)});
        raise();
        builder.SetInsertPoint(ok);
    }

    // ---------- statements ----------
    void block(const Block& statements) {
        scopes.emplace_back();
        for (const auto& s : statements) {
            if (terminated()) break;  // code after RETURN, BREAK, CONTINUE, FAIL
            statement(*s);
        }
        if (!terminated()) freeFrom(scopes.size() - 1);
        scopes.pop_back();
    }

    void statement(const Stmt& s) {
        if (terminated()) return;
        if (!pending.empty())
            throw std::runtime_error("internal compiler error: a value was not freed");
        switch (s.kind) {
            case Stmt::Kind::VarDecl: {
                Value* value = owned(*s.expr, s.type);
                auto* slot = newSlot(typeOf(s.type), s.name);
                builder.CreateStore(value, slot);
                scopes.back()[s.name] = {slot, s.type};
                break;
            }
            case Stmt::Kind::Assign: assign(s); break;
            case Stmt::Kind::If: ifStatement(s); break;
            case Stmt::Kind::While: whileStatement(s); break;
            case Stmt::Kind::For:
                if (s.type.managed()) forEach(s);
                else forStatement(s);
                break;
            case Stmt::Kind::Unpack: {
                Value* values = expression(*s.expr);  // each one is now ours
                for (unsigned i = 0; i < s.targets.size(); ++i) {
                    const Stmt::Target& target = s.targets[i];
                    const Type& part = (*s.expr->type.parts)[i];
                    Value* value = builder.CreateExtractValue(values, i);
                    if (target.type.nullable && !part.nullable) value = wrap(value, target.type);
                    auto* slot = newSlot(typeOf(target.type), target.name);
                    builder.CreateStore(value, slot);
                    scopes.back()[target.name] = {slot, target.type};
                }
                break;
            }
            case Stmt::Kind::Return:
                if (s.expr) {
                    Value* value = returnType.isTuple() ? several(s)
                                                        : owned(*s.expr, returnType);
                    freeFrom(0);
                    leave();
                    builder.CreateRet(value);
                } else {
                    freeFrom(0);
                    leave();
                    builder.CreateRetVoid();
                }
                break;
            case Stmt::Kind::Break:
                freeFrom(loops.back().depth);
                builder.CreateBr(loops.back().end);
                break;
            case Stmt::Kind::Continue:
                freeFrom(loops.back().depth);
                builder.CreateBr(loops.back().next);
                break;
            case Stmt::Kind::Say: {
                // evaluate everything first: a called CUE may print too
                std::vector<Value*> values;
                for (const auto& part : s.parts) values.push_back(expression(*part));
                // SAY writes a whole line with the prefix; PRINT and EPRINT just the values
                if (s.op == "SAY") callRuntime("axms_begin", {});
                if (s.op == "EPRINT") callRuntime("axms_to_stderr", {});
                for (size_t i = 0; i < values.size(); ++i)
                    print(values[i], s.parts[i]->type);
                callRuntime(s.op == "SAY" ? "axms_end" : "axms_print_end", {});
                for (size_t i = 0; i < values.size(); ++i) discard(*s.parts[i], values[i]);
                break;
            }
            case Stmt::Kind::Switch: switchStatement(s); break;
            case Stmt::Kind::Case: break;  // handled by Switch
            case Stmt::Kind::Attempt: attemptStatement(s); break;
            case Stmt::Kind::Expression:
                if (s.expr->kind == Expr::Kind::Call && s.expr->text == "FAIL") {
                    const Expr& message = *s.expr->args[0];
                    Value* value = expression(message);
                    callRuntime("axms_fail", {builder.getInt32(s.line), value});
                    discard(message, value);
                    raise();
                } else {
                    Value* value = expression(*s.expr);
                    if (s.expr->type.isTuple()) {
                        const std::vector<Type>& parts = *s.expr->type.parts;
                        for (unsigned i = 0; i < parts.size(); ++i)
                            release(builder.CreateExtractValue(value, i), parts[i]);
                    } else {
                        discard(*s.expr, value);
                    }
                }
                break;
        }
    }

    void attemptStatement(const Stmt& s) {
        BasicBlock* caught = newBlock("otherwise");
        BasicBlock* end = newBlock("endattempt");
        handlers.push_back({caught, scopes.size()});
        block(s.body);
        handlers.pop_back();
        if (!terminated()) builder.CreateBr(end);

        builder.SetInsertPoint(caught);
        scopes.emplace_back();
        auto* message = newSlot(builder.getPtrTy(), s.name);
        auto* line = newSlot(builder.getInt64Ty(), s.indexName);
        builder.CreateStore(runtime("axms_error_line", builder.getInt64Ty(), {}), line);
        // takes the message and clears the error
        builder.CreateStore(runtime("axms_error_take", builder.getPtrTy(), {}), message);
        scopes.back()[s.name] = {message, Type::Str};
        scopes.back()[s.indexName] = {line, Type::Int64};
        block(s.elseBody);
        if (!terminated()) {
            freeFrom(scopes.size() - 1);
            builder.CreateBr(end);
        }
        scopes.pop_back();

        builder.SetInsertPoint(end);
        if (end->hasNPredecessors(0)) builder.CreateUnreachable();
    }

    // the operator of +=, -=, ... on the old value and the new one
    Value* combine(const std::string& op, Value* old, const Expr& right, Value* value,
                   const Type& type, int line) {
        if (type != Type::Str) return arithmetic(op, old, value, type, line);
        Value* joined = concat(old, value);
        discard(right, value);
        return joined;
    }

    Value* concat(Value* a, Value* b) {
        return runtime("axms_str_concat", builder.getPtrTy(), {a, b});
    }

    void assign(const Stmt& s) {
        const Variable variable = find(s.name);
        const std::string op = s.op.substr(0, s.op.size() - 1);

        if (s.target) {  // name[i] = value, name["k"][j] = value
            const Expr& source = *s.target->args[0];
            const Expr& subscript = *s.target->args[1];
            const Type item = s.target->type;
            const bool plain = s.op == "=";
            Value* value = plain ? owned(*s.expr, item) : expression(*s.expr);
            if (plain) hold(value, item);
            Path path = prepare(source);
            Value* key = expression(subscript);
            // the address is taken last: the expressions above may resize it
            Value* holder = walk(path);
            Value* address;
            if (source.type.isList()) {
                address = itemAddress(holder, key, s.line);
            } else if (plain) {  // adds the key when it is new
                address = runtime("axms_dict_slot", builder.getPtrTy(),
                                  {holder, keyBits(key, subscript.type)});
            } else {
                address = dictFind(holder, key, subscript.type, s.line);
            }
            discard(subscript, key);

            if (!plain) {
                Value* old = builder.CreateLoad(typeOf(item), address);
                value = combine(op, old, *s.expr, value, item, s.line);
                release(old, item);
            } else {
                unhold(value);
                if (item.managed()) release(builder.CreateLoad(typeOf(item), address), item);
            }
            builder.CreateStore(value, address);
            finish(path);
            return;
        }

        Value* value;
        if (s.op != "=") {  // numbers and STR
            Value* right = expression(*s.expr);
            Value* old = load(variable);
            // a checked nullable value is still stored as {has a value, value}
            Value* current = pointerOf(old, variable.type);
            value = combine(op, current, *s.expr, right, variable.type.notNull(), s.line);
            release(current, variable.type.notNull());
            if (variable.type.nullable)
                value = builder.CreateInsertValue(old, value, 1);
        } else {
            value = owned(*s.expr, variable.type);  // copy first: a = a
            freeVariable(variable);
        }
        builder.CreateStore(value, variable.slot);
    }

    // ---------- DICT keys travel as 64 bits ----------
    Value* keyBits(Value* key, const Type& type) {
        if (type == Type::Str) return builder.CreatePtrToInt(key, builder.getInt64Ty());
        return builder.CreateZExt(key, builder.getInt64Ty());
    }

    Value* dictFind(Value* dict, Value* key, const Type& keyType, int line) {
        Value* address = runtime("axms_dict_at", builder.getPtrTy(),
                                 {dict, keyBits(key, keyType), builder.getInt32(line)});
        check();
        return address;
    }

    Value* itemAddress(Value* list, Value* index, int line) {
        Value* address = runtime("axms_list_at", builder.getPtrTy(),
                                 {list, index, builder.getInt32(line)});
        check();
        return address;
    }

    void print(Value* value, const Type& type) {
        if (type.isList() || type.isDict()) {
            callRuntime("axms_print", {value, constantText(describe(type))});
        } else if (isSigned(type)) {
            callRuntime("axms_int", {builder.CreateSExt(value, builder.getInt64Ty())});
        } else if (isUnsigned(type)) {
            callRuntime("axms_uint", {builder.CreateZExt(value, builder.getInt64Ty())});
        } else if (type == Type::Float32) {
            callRuntime("axms_float32",
                        {builder.CreateFPExt(value, builder.getDoubleTy())});
        } else if (type == Type::Float64) {
            callRuntime("axms_float", {value});
        } else if (type == Type::Bool) {
            callRuntime("axms_bool",
                        {builder.CreateZExt(value, builder.getInt32Ty())});
        } else if (type == Type::Char) {
            callRuntime("axms_char", {builder.CreateZExt(value, builder.getInt32Ty())});
        } else if (type == Type::Str) {
            callRuntime("axms_str", {value});
        } else if (type.isEnum()) {
            callRuntime("axms_enum", {value, constantText(describe(type))});
        }
    }

    void ifStatement(const Stmt& s) {
        Value* condition = expression(*s.expr);
        BasicBlock* then = newBlock("then");
        BasicBlock* other = newBlock("else");
        BasicBlock* end = newBlock("endif");
        builder.CreateCondBr(condition, then, other);

        builder.SetInsertPoint(then);
        block(s.body);
        if (!terminated()) builder.CreateBr(end);

        builder.SetInsertPoint(other);
        block(s.elseBody);
        if (!terminated()) builder.CreateBr(end);

        builder.SetInsertPoint(end);
        if (end->hasNPredecessors(0)) builder.CreateUnreachable();
    }

    void switchStatement(const Stmt& s) {
        // evaluated once and kept in a hidden variable, so a STR is freed
        // even when a CASE leaves with RETURN, BREAK, or CONTINUE
        const Type type = s.expr->type;
        Value* value = owned(*s.expr, type);
        scopes.emplace_back();
        auto* holder = newSlot(typeOf(type), "switch");
        builder.CreateStore(value, holder);
        scopes.back()["$switch"] = {holder, type};
        BasicBlock* end = newBlock("endswitch");

        for (const auto& c : s.body) {
            BasicBlock* body = newBlock("case");
            std::vector<const Expr*> values{c->expr.get()};
            for (const auto& more : c->values) values.push_back(more.get());
            BasicBlock* next = nullptr;
            for (const Expr* one : values) {
                if (next) builder.SetInsertPoint(next);
                next = newBlock("nextcase");
                Value* wanted = expression(*one);
                Value* subject = builder.CreateLoad(typeOf(type), holder);
                Value* same;
                if (type == Type::Str) {
                    same = builder.CreateICmpEQ(compareText(subject, wanted), builder.getInt32(0));
                    discard(*one, wanted);
                } else {
                    same = builder.CreateICmpEQ(subject, wanted);
                }
                builder.CreateCondBr(same, body, next);
            }
            builder.SetInsertPoint(body);
            block(c->body);
            if (!terminated()) builder.CreateBr(end);
            builder.SetInsertPoint(next);
        }

        block(s.elseBody);
        if (!terminated()) builder.CreateBr(end);
        builder.SetInsertPoint(end);
        if (end->hasNPredecessors(0)) builder.CreateUnreachable();
        else freeFrom(scopes.size() - 1);
        scopes.pop_back();
    }

    Value* compareText(Value* a, Value* b) {
        return runtime("axms_str_compare", builder.getInt32Ty(), {a, b});
    }

    // ==, <, ... on STR, and ==, != on LIST and DICT
    Value* compareHeap(const Expr& e, Value* a, Value* b) {
        const Type type = e.args[0]->type;
        const std::string& op = e.text;
        Value* result;
        const bool order = (type.isList() || type.isDict()) && op != "==" && op != "!=";
        if (type == Type::Str || order) {
            using P = llvm::CmpInst::Predicate;
            const P predicate = op == "==" ? P::ICMP_EQ : op == "!=" ? P::ICMP_NE
                                : op == "<" ? P::ICMP_SLT : op == ">" ? P::ICMP_SGT
                                : op == "<=" ? P::ICMP_SLE : P::ICMP_SGE;
            const char* compare = type.isDict() ? "axms_dict_compare" : "axms_list_compare";
            Value* compared = order ? runtime(compare, builder.getInt32Ty(), {a, b})
                                    : compareText(a, b);
            result = builder.CreateICmp(predicate, compared, builder.getInt32(0));
        } else {
            Value* same = runtime("axms_equal", builder.getInt32Ty(),
                                  {a, b, constantText(describe(type))});
            result = op == "==" ? builder.CreateICmpNE(same, builder.getInt32(0))
                                : builder.CreateICmpEQ(same, builder.getInt32(0));
        }
        discard(*e.args[0], a);
        discard(*e.args[1], b);
        return result;
    }

    Value* isType(const Expr& e) {
        const Expr& subject = *e.args[0];
        Value* value = expression(subject);
        const Type type = subject.type;
        Value* result;
        if (type.notNull() != e.asked.notNull())
            result = builder.getInt1(false);
        else if (type.nullable && !e.asked.nullable)
            result = builder.CreateExtractValue(value, 0);
        else
            result = builder.getInt1(true);
        discard(subject, value);
        return result;
    }

    // a hidden variable, so an error inside the CUE still frees it
    llvm::AllocaInst* keep(const std::string& name, Value* value, const Type& type) {
        auto* slot = newSlot(typeOf(type), name);
        builder.CreateStore(value, slot);
        scopes.back()[name] = {slot, type};
        return slot;
    }

    // MAP, FILTER, REDUCE over a copy of the list
    Value* apply(const Expr& e) {
        const Type listType = e.args[0]->type;
        const Type item = listType.element();
        const std::string& name = e.text;
        const Task& task = *signatures.at(e.args[1]->text);
        const Type result = task.returnType;

        Value* source = owned(*e.args[0], listType);
        scopes.emplace_back();
        auto* input = keep("$input", source, listType);
        llvm::AllocaInst* output;
        if (name == "REDUCE") {
            output = keep("$output", owned(*e.args[2], result), result);
        } else {
            const Type element = name == "MAP" ? result : item;
            output = keep("$output",
                          runtime("axms_list_new", builder.getPtrTy(),
                                  {constantText(describe(element)), builder.getInt64(0)}),
                          Type::listOf(element));
        }
        auto* counter = newSlot(builder.getInt64Ty(), "counter");
        builder.CreateStore(builder.getInt64(0), counter);

        BasicBlock* test = newBlock("apply");
        BasicBlock* body = newBlock("applybody");
        BasicBlock* end = newBlock("endapply");
        builder.CreateBr(test);
        builder.SetInsertPoint(test);
        Value* length = runtime("axms_list_length", builder.getInt64Ty(),
                                {builder.CreateLoad(builder.getPtrTy(), input)});
        Value* i = builder.CreateLoad(builder.getInt64Ty(), counter);
        builder.CreateCondBr(builder.CreateICmpSLT(i, length), body, end);

        builder.SetInsertPoint(body);
        Value* address = itemAddress(builder.CreateLoad(builder.getPtrTy(), input),
                                     builder.CreateLoad(builder.getInt64Ty(), counter), e.line);
        Value* current = builder.CreateLoad(typeOf(item), address);
        std::vector<Value*> args;
        if (name == "REDUCE") {  // the total now belongs to the CUE
            args.push_back(builder.CreateLoad(typeOf(result), output));
            builder.CreateStore(llvm::Constant::getNullValue(typeOf(result)), output);
        }
        args.push_back(clone(current, item));
        Value* answer = builder.CreateCall(tasks.at(task.name), args);
        check();
        if (name == "REDUCE") {
            builder.CreateStore(answer, output);
        } else if (name == "MAP") {
            Value* list = builder.CreateLoad(builder.getPtrTy(), output);
            builder.CreateStore(answer,
                                runtime("axms_list_push", builder.getPtrTy(), {list}));
        } else {
            BasicBlock* kept = newBlock("keep");
            BasicBlock* next = newBlock("next");
            builder.CreateCondBr(answer, kept, next);
            builder.SetInsertPoint(kept);
            Value* again = itemAddress(builder.CreateLoad(builder.getPtrTy(), input),
                                       builder.CreateLoad(builder.getInt64Ty(), counter), e.line);
            Value* copy = clone(builder.CreateLoad(typeOf(item), again), item);
            Value* list = builder.CreateLoad(builder.getPtrTy(), output);
            builder.CreateStore(copy, runtime("axms_list_push", builder.getPtrTy(), {list}));
            builder.CreateBr(next);
            builder.SetInsertPoint(next);
        }
        builder.CreateStore(builder.CreateAdd(builder.CreateLoad(builder.getInt64Ty(), counter),
                                              builder.getInt64(1)),
                            counter);
        builder.CreateBr(test);

        builder.SetInsertPoint(end);
        Value* value = builder.CreateLoad(output->getAllocatedType(), output);
        release(builder.CreateLoad(builder.getPtrTy(), input), listType);
        scopes.pop_back();
        return value;
    }

    void whileStatement(const Stmt& s) {
        BasicBlock* test = newBlock("while");
        BasicBlock* body = newBlock("do");
        BasicBlock* end = newBlock("endwhile");
        builder.CreateBr(test);

        builder.SetInsertPoint(test);
        Value* condition = expression(*s.expr);
        builder.CreateCondBr(condition, body, end);

        builder.SetInsertPoint(body);
        loops.push_back({test, end, scopes.size()});
        block(s.body);
        loops.pop_back();
        if (!terminated()) builder.CreateBr(test);

        builder.SetInsertPoint(end);
    }

    void forStatement(const Stmt& s) {
        // both evaluated once
        Value* first = s.start ? expression(*s.start) : builder.getInt64(0);
        Value* limit = expression(*s.expr);
        Value* stride = builder.getInt64(1);
        if (s.stride) {
            stride = expression(*s.stride);
            failIf(builder.CreateICmpEQ(stride, builder.getInt64(0)), s.line, "STEP cannot be 0");
        }
        // hidden counter: assigning to the loop variable cannot break the loop
        auto* counter = newSlot(builder.getInt64Ty(), "counter");
        auto* variable = newSlot(builder.getInt64Ty(), s.name);
        builder.CreateStore(first, counter);

        BasicBlock* test = newBlock("for");
        BasicBlock* body = newBlock("body");
        BasicBlock* step = newBlock("step");
        BasicBlock* end = newBlock("endfor");
        builder.CreateBr(test);

        builder.SetInsertPoint(test);
        Value* i = builder.CreateLoad(builder.getInt64Ty(), counter);
        Value* more = builder.CreateICmpSLT(i, limit);
        if (s.stride)  // a negative STEP counts down
            more = builder.CreateSelect(builder.CreateICmpSGT(stride, builder.getInt64(0)), more,
                                        builder.CreateICmpSGT(i, limit));
        builder.CreateCondBr(more, body, end);

        builder.SetInsertPoint(body);
        builder.CreateStore(builder.CreateLoad(builder.getInt64Ty(), counter), variable);
        scopes.emplace_back();
        scopes.back()[s.name] = {variable, Type::Int64};
        loops.push_back({step, end, scopes.size() - 1});
        block(s.body);
        loops.pop_back();
        scopes.pop_back();
        if (!terminated()) builder.CreateBr(step);

        builder.SetInsertPoint(step);
        Value* current = builder.CreateLoad(builder.getInt64Ty(), counter);
        // stepping past the largest or smallest INT also ends the loop
        Value* pair = builder.CreateBinaryIntrinsic(llvm::Intrinsic::sadd_with_overflow,
                                                    current, stride);
        builder.CreateStore(builder.CreateExtractValue(pair, 0), counter);
        builder.CreateCondBr(builder.CreateExtractValue(pair, 1), end, test);

        builder.SetInsertPoint(end);
    }

    // FOR over a LIST, DICT, or STR runs over a copy,
    // so the collection may change inside the loop
    void forEach(const Stmt& s) {
        Type item;
        Type listType = s.type;
        Value* list;
        Value* pairs = nullptr;  // FOR (k, v IN dict) reads the values from a copy
        if (s.type.isDict()) {  // a list of the keys
            item = s.type.keyType();
            listType = Type::listOf(item);
            if (!s.valueName.empty()) {
                pairs = owned(*s.expr, s.type);
                list = runtime("axms_dict_keys", builder.getPtrTy(), {pairs});
            } else {
                Value* dict = expression(*s.expr);
                list = runtime("axms_dict_keys", builder.getPtrTy(), {dict});
                discard(*s.expr, dict);
            }
        } else if (s.type == Type::Str) {  // a list of the characters
            item = Type::Char;
            listType = Type::listOf(item);
            Value* text = expression(*s.expr);
            list = runtime("axms_str_chars", builder.getPtrTy(),
                           {text, builder.getInt32(s.line)});
            check();
            discard(*s.expr, text);
        } else {
            item = s.type.element();
            list = owned(*s.expr, listType);
        }
        scopes.emplace_back();
        auto* holder = newSlot(builder.getPtrTy(), "each");
        builder.CreateStore(list, holder);
        scopes.back()["$each"] = {holder, listType};  // freed on RETURN too
        llvm::AllocaInst* source = nullptr;
        if (pairs) source = keep("$pairs", pairs, s.type);

        auto* counter = newSlot(builder.getInt64Ty(), "counter");
        auto* variable = newSlot(typeOf(item), s.name);
        builder.CreateStore(builder.getInt64(0), counter);

        BasicBlock* test = newBlock("for");
        BasicBlock* body = newBlock("body");
        BasicBlock* step = newBlock("step");
        BasicBlock* end = newBlock("endfor");
        builder.CreateBr(test);

        builder.SetInsertPoint(test);
        Value* length = runtime("axms_list_length", builder.getInt64Ty(),
                                {builder.CreateLoad(builder.getPtrTy(), holder)});
        Value* i = builder.CreateLoad(builder.getInt64Ty(), counter);
        builder.CreateCondBr(builder.CreateICmpSLT(i, length), body, end);

        builder.SetInsertPoint(body);
        Value* address = itemAddress(builder.CreateLoad(builder.getPtrTy(), holder),
                                     builder.CreateLoad(builder.getInt64Ty(), counter),
                                     s.line);
        // the loop variable owns a copy, like any variable
        builder.CreateStore(clone(builder.CreateLoad(typeOf(item), address), item),
                            variable);
        scopes.emplace_back();
        scopes.back()[s.name] = {variable, item};
        if (pairs) {
            const Type valueType = s.type.element();
            Value* key = builder.CreateLoad(typeOf(item), variable);
            Value* found = dictFind(builder.CreateLoad(builder.getPtrTy(), source), key, item,
                                    s.line);
            auto* slot = newSlot(typeOf(valueType), s.valueName);
            builder.CreateStore(clone(builder.CreateLoad(typeOf(valueType), found), valueType),
                                slot);
            scopes.back()[s.valueName] = {slot, valueType};
        }
        if (!s.indexName.empty()) {  // a copy of the hidden counter
            auto* position = newSlot(builder.getInt64Ty(), s.indexName);
            builder.CreateStore(builder.CreateLoad(builder.getInt64Ty(), counter), position);
            scopes.back()[s.indexName] = {position, Type::Int64};
        }
        loops.push_back({step, end, scopes.size() - 1});
        block(s.body);
        loops.pop_back();
        if (!terminated()) freeFrom(scopes.size() - 1);
        scopes.pop_back();
        if (!terminated()) builder.CreateBr(step);

        builder.SetInsertPoint(step);
        Value* current = builder.CreateLoad(builder.getInt64Ty(), counter);
        builder.CreateStore(builder.CreateAdd(current, builder.getInt64(1)), counter);
        builder.CreateBr(test);

        builder.SetInsertPoint(end);
        freeFrom(scopes.size() - 1);
        scopes.pop_back();
    }

    // ---------- expressions ----------
    // a new heap value stays held until it is discarded or taken over
    Value* expression(const Expr& e) {
        Value* value = evaluate(e);
        if (temporary(e)) hold(value, e.type);
        return value;
    }

    Value* evaluate(const Expr& e) {
        switch (e.kind) {
            case Expr::Kind::Int:
                return llvm::ConstantInt::get(typeOf(e.type),
                                              std::stoull(e.text));
            case Expr::Kind::Float:
                return llvm::ConstantFP::get(typeOf(e.type), e.text);
            case Expr::Kind::Char:
                return builder.getInt8(static_cast<uint8_t>(e.text[0]));
            case Expr::Kind::Str: return constantText(e.text);
            case Expr::Kind::Enum: return builder.getInt32(std::stoi(e.text));
            case Expr::Kind::Is: return isType(e);
            case Expr::Kind::Bool: return builder.getInt1(e.text == "TRUE");
            case Expr::Kind::Name: {
                const Variable v = find(e.text);
                Value* value = load(v);
                // the checker proved it is not NULL here
                if (v.type.nullable && !e.type.nullable)
                    value = builder.CreateExtractValue(value, 1);
                return e.shared ? clone(value, e.type) : value;
            }
            case Expr::Kind::Null:
                return llvm::Constant::getNullValue(typeOf(e.type));
            case Expr::Kind::List: return listLiteral(e);
            case Expr::Kind::Dict: return dictLiteral(e);
            case Expr::Kind::Index: return index(e);
            case Expr::Kind::Method: return method(e);
            case Expr::Kind::Text: return joinText(e);
            case Expr::Kind::Unary: return unary(e);
            case Expr::Kind::Binary: return binary(e);
            case Expr::Kind::Call: return call(e);
        }
        return nullptr;
    }

    // "a {x} b"
    Value* joinText(const Expr& e) {
        Value* result = runtime("axms_str_copy", builder.getPtrTy(), {constantText("")});
        for (const auto& piece : e.args) {
            hold(result, Type::Str);
            Value* value = expression(*piece);
            Value* text = piece->type == Type::Str ? value : toText(value, piece->type);
            unhold(result);
            Value* joined = concat(result, text);
            release(result, Type::Str);
            if (piece->type != Type::Str) release(text, Type::Str);
            discard(*piece, value);
            result = joined;
        }
        return result;
    }

    Value* listLiteral(const Expr& e) {
        const Type item = e.type.element();
        std::vector<Value*> items;
        for (const auto& arg : e.args) {
            items.push_back(owned(*arg, item));
            hold(items.back(), item);
        }
        Value* list = runtime("axms_list_new", builder.getPtrTy(),
                              {constantText(describe(item)),
                               builder.getInt64(items.size())});
        for (size_t i = 0; i < items.size(); ++i) {
            unhold(items[i]);
            builder.CreateStore(items[i],
                                runtime("axms_list_at", builder.getPtrTy(),
                                        {list, builder.getInt64(i),
                                         builder.getInt32(e.line)}));
        }
        return list;
    }

    Value* dictLiteral(const Expr& e) {
        const Type keyType = e.type.keyType();
        const Type item = e.type.element();
        Value* dict = runtime("axms_dict_new", builder.getPtrTy(),
                              {constantText(describe(keyType)),
                               constantText(describe(item))});
        hold(dict, e.type);
        for (size_t i = 0; i < e.args.size(); i += 2) {
            Value* key = expression(*e.args[i]);
            Value* value = owned(*e.args[i + 1], item);
            Value* address = runtime("axms_dict_slot", builder.getPtrTy(),
                                     {dict, keyBits(key, keyType)});
            discard(*e.args[i], key);
            // a repeated key keeps the last value
            if (item.managed()) release(builder.CreateLoad(typeOf(item), address), item);
            builder.CreateStore(value, address);
        }
        unhold(dict);
        return dict;
    }

    // 'root[i]["k"]' looked at in place, without copying what is inside.
    // prepare() runs every user expression; walk() then only follows pointers,
    // so nothing can free a container in between.
    struct Path {
        const Expr* root;
        Value* value;
        std::vector<const Expr*> steps;  // Index expressions, outermost first
        std::vector<Value*> positions;
    };

    Path prepare(const Expr& e) {
        Path path;
        const Expr* node = &e;
        while (node->kind == Expr::Kind::Index &&
               (node->args[0]->type.isList() || node->args[0]->type.isDict())) {
            path.steps.insert(path.steps.begin(), node);
            node = node->args[0].get();
        }
        path.root = node;
        // a SHARED variable is read in walk(), after the CUEs in the positions ran
        path.value = isShared(*node) ? nullptr : expression(*node);
        for (const Expr* step : path.steps)
            path.positions.push_back(expression(*step->args[1]));
        return path;
    }

    static bool isShared(const Expr& e) { return e.kind == Expr::Kind::Name && e.shared; }

    Value* walk(const Path& path) {
        Value* value = isShared(*path.root) ? load(find(path.root->text)) : path.value;
        for (size_t i = 0; i < path.steps.size(); ++i) {
            const Expr& step = *path.steps[i];
            Value* address =
                step.args[0]->type.isList()
                    ? itemAddress(value, path.positions[i], step.line)
                    : dictFind(value, path.positions[i], step.args[1]->type, step.line);
            value = builder.CreateLoad(typeOf(step.type), address);
        }
        return value;
    }

    void finish(const Path& path) {
        for (size_t i = 0; i < path.steps.size(); ++i)
            discard(*path.steps[i]->args[1], path.positions[i]);
        if (!isShared(*path.root)) discard(*path.root, path.value);
    }

    Value* index(const Expr& e) {
        const Expr& source = *e.args[0];
        if (source.type == Type::Str) {
            Path path = prepare(source);
            Value* position = expression(*e.args[1]);
            Value* result = runtime("axms_str_at", builder.getInt8Ty(),
                                    {walk(path), position, builder.getInt32(e.line)});
            check();
            finish(path);
            return result;
        }
        Path path = prepare(e);
        // a copy: the item may be removed or replaced
        Value* result = clone(walk(path), e.type);
        finish(path);
        return result;
    }

    Value* method(const Expr& e) {
        const Expr& source = *e.args[0];
        if (e.text == "MAP" || e.text == "FILTER" || e.text == "REDUCE") return apply(e);
        Path path = prepare(source);
        Value* result;
        if (source.type == Type::Str) result = textMethod(e, path);
        else if (source.type.isList()) result = listMethod(e, path);
        else result = dictMethod(e, path);
        finish(path);
        return result;
    }

    Value* textMethod(const Expr& e, const Path& path) {
        std::vector<Value*> values;
        for (size_t i = 1; i < e.args.size(); ++i) values.push_back(expression(*e.args[i]));
        std::vector<Value*> args = {walk(path)};
        args.insert(args.end(), values.begin(), values.end());

        const std::string& name = e.text;
        std::string function = "axms_str_";
        for (char c : name) function += static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        const bool from = name == "FIND" && e.args.size() == 3;
        if (from) function = "axms_str_find_from";
        const bool fails = name == "SLICE" || name == "SPLIT" || name == "REPLACE" ||
                           name == "REPEAT" || name == "COUNT" || name == "PAD_LEFT" ||
                           name == "PAD_RIGHT" || from;
        if (fails) args.push_back(builder.getInt32(e.line));

        const bool boolean = name == "HAS" || name == "STARTS_WITH" || name == "ENDS_WITH";
        if (name == "LEN") function = "axms_str_length";
        llvm::Type* type = boolean ? builder.getInt32Ty()
                           : e.type == Type::Int64 ? static_cast<llvm::Type*>(builder.getInt64Ty())
                                                   : builder.getPtrTy();
        Value* result = runtime(function, type, args);
        if (fails) check();
        if (boolean) result = builder.CreateICmpNE(result, builder.getInt32(0));
        for (size_t i = 0; i < values.size(); ++i) discard(*e.args[i + 1], values[i]);
        return result;
    }

    Value* listMethod(const Expr& e, const Path& path) {
        const Type listType = e.args[0]->type;
        const Type item = listType.element();
        const std::string& name = e.text;
        Value* line = builder.getInt32(e.line);

        if (name == "LEN")
            return runtime("axms_list_length", builder.getInt64Ty(), {walk(path)});
        if (name == "PUSH") {
            Value* value = owned(*e.args[1], item);
            hold(value, item);
            Value* list = walk(path);
            unhold(value);
            builder.CreateStore(value,
                                runtime("axms_list_push", builder.getPtrTy(), {list}));
            return nullptr;
        }
        if (name == "POP") {  // the item now belongs to whoever receives it
            Value* address = runtime("axms_list_pop", builder.getPtrTy(), {walk(path), line});
            check();
            return builder.CreateLoad(typeOf(e.type), address);
        }
        if (name == "INSERT") {
            Value* index = expression(*e.args[1]);
            Value* value = owned(*e.args[2], item);
            hold(value, item);
            Value* address = runtime("axms_list_insert", builder.getPtrTy(),
                                     {walk(path), index, line});
            check();
            unhold(value);
            builder.CreateStore(value, address);
            return nullptr;
        }
        if (name == "HAS" || name == "FIND" || name == "COUNT") {
            Value* value = owned(*e.args[1], item);
            hold(value, item);
            auto* needle = newSlot(typeOf(item), "needle");
            builder.CreateStore(value, needle);
            Value* found = runtime(name == "COUNT" ? "axms_list_count" : "axms_list_find",
                                   builder.getInt64Ty(), {walk(path), needle});
            unhold(value);
            release(value, item);
            return name == "HAS" ? builder.CreateICmpSGE(found, builder.getInt64(0)) : found;
        }
        if (name == "REMOVE") {
            Value* index = expression(*e.args[1]);
            callRuntime("axms_list_remove", {walk(path), index, line});
            check();
            return nullptr;
        }
        if (name == "SLICE") {
            Value* start = expression(*e.args[1]);
            Value* end = expression(*e.args[2]);
            Value* result = runtime("axms_list_slice", builder.getPtrTy(),
                                    {walk(path), start, end, line});
            check();
            return result;
        }
        if (name == "SUM" || name == "MIN" || name == "MAX") {
            auto* out = newSlot(typeOf(item), "result");
            if (name == "SUM")
                callRuntime("axms_list_sum", {walk(path), out, line});
            else
                callRuntime("axms_list_extreme",
                            {walk(path), out, builder.getInt32(name == "MAX"), line});
            check();
            return builder.CreateLoad(typeOf(item), out);
        }
        if (name == "EXTEND") {
            Value* other = expression(*e.args[1]);
            callRuntime("axms_list_extend", {walk(path), other});
            discard(*e.args[1], other);
            return nullptr;
        }
        if (name == "JOIN") {
            Value* separator = expression(*e.args[1]);
            Value* result = runtime("axms_list_join", builder.getPtrTy(),
                                    {walk(path), separator});
            discard(*e.args[1], separator);
            return result;
        }
        if (name == "SORT" && e.args.size() == 2) {
            llvm::Function* before = comparator(*signatures.at(e.args[1]->text), item);
            // a copy is sorted, so the CUE cannot pull the items away under the sort
            Value* copy = clone(walk(path), listType);
            hold(copy, listType);
            callRuntime("axms_list_sort_by", {copy, before});
            check();
            Value* list = walk(path);
            unhold(copy);
            callRuntime("axms_list_replace", {list, copy});
            return nullptr;
        }
        // SORT, REVERSE, CLEAR
        const std::string function = name == "SORT" ? "axms_list_sort"
                                     : name == "REVERSE" ? "axms_list_reverse"
                                                         : "axms_list_clear";
        callRuntime(function, {walk(path)});
        return nullptr;
    }

    // what the runtime's sort calls: two item addresses in, "a goes first" out
    llvm::Function* comparator(const Task& task, const Type& item) {
        auto* pointer = builder.getPtrTy();
        auto* type = llvm::FunctionType::get(builder.getInt32Ty(), {pointer, pointer}, false);
        auto* thunk = llvm::Function::Create(type, llvm::Function::InternalLinkage,
                                             "before_" + task.name, module);
        const auto back = builder.saveIP();
        builder.SetInsertPoint(BasicBlock::Create(context, "entry", thunk));
        std::vector<Value*> args;
        for (llvm::Argument& address : thunk->args())
            args.push_back(clone(builder.CreateLoad(typeOf(item), &address), item));
        Value* answer = builder.CreateCall(tasks.at(task.name), args);
        builder.CreateRet(builder.CreateZExt(answer, builder.getInt32Ty()));
        builder.restoreIP(back);
        return thunk;
    }

    Value* dictMethod(const Expr& e, const Path& path) {
        if (e.text == "LEN")
            return runtime("axms_dict_length", builder.getInt64Ty(), {walk(path)});
        if (e.text == "KEYS" || e.text == "VALUES")
            return runtime(e.text == "KEYS" ? "axms_dict_keys" : "axms_dict_values",
                           builder.getPtrTy(), {walk(path)});
        if (e.text == "CLEAR") {
            callRuntime("axms_dict_clear", {walk(path)});
            return nullptr;
        }
        const Expr& key = *e.args[1];
        Value* value = expression(key);
        Value* holder = walk(path);
        Value* result = nullptr;
        if (e.text == "HAS") {
            Value* found = runtime("axms_dict_has", builder.getInt32Ty(),
                                   {holder, keyBits(value, key.type)});
            result = builder.CreateICmpNE(found, builder.getInt32(0));
        } else {
            callRuntime("axms_dict_remove",
                        {holder, keyBits(value, key.type), builder.getInt32(e.line)});
            check();
        }
        discard(key, value);
        return result;
    }

    // ---------- @LOAD <math> and @LOAD <random> ----------
    Value* widen(Value* value, const Type& type) {
        return isSigned(type) ? builder.CreateSExt(value, builder.getInt64Ty())
                              : builder.CreateZExt(value, builder.getInt64Ty());
    }

    Value* greater(Value* a, Value* b, const Type& type) {
        if (isFloating(type)) return builder.CreateFCmpOGT(a, b);
        return isSigned(type) ? builder.CreateICmpSGT(a, b) : builder.CreateICmpUGT(a, b);
    }

    // MIN, MAX, and CLAMP of anything with NAN is NAN
    Value* orNan(Value* result, const std::vector<Value*>& values, const Type& type) {
        if (!isFloating(type)) return result;
        for (Value* v : values)
            result = builder.CreateSelect(builder.CreateFCmpUNO(v, v), v, result);
        return result;
    }

    // the largest value of an integer type
    Value* largest(const Type& type) {
        const int bits = bitsOf(type) - (isSigned(type) ? 1 : 0);
        return builder.getInt64(UINT64_MAX >> (64 - bits));
    }

    Value* builtin(const Expr& e) {
        const std::string& name = e.text;
        Value* line = builder.getInt32(e.line);
        llvm::Type* real = builder.getDoubleTy();
        llvm::Type* wide = builder.getInt64Ty();

        if (name == "NOW") return runtime("axms_now", wide, {});
        if (name == "CLOCK") return runtime("axms_clock", real, {});
        static const std::vector<std::string> fields = {"YEAR", "MONTH", "DAY",
                                                        "HOUR", "MINUTE", "SECOND"};
        for (size_t i = 0; i < fields.size(); ++i)
            if (name == fields[i])
                return runtime("axms_local_time", wide, {builder.getInt32(i)});

        if (name == "TYPE") {
            const Expr& subject = *e.args[0];
            discard(subject, expression(subject));
            return runtime("axms_str_copy", builder.getPtrTy(),
                           {constantText(typeName(subject.type))});
        }
        if (name == "EXIT") {
            Value* code = e.args.empty() ? builder.getInt64(0) : expression(*e.args[0]);
            failIf(builder.CreateICmpUGT(code, builder.getInt64(255)), e.line,
                   "EXIT() code must be 0 to 255");
            callRuntime("axms_exit", {code});
            builder.CreateUnreachable();
            return nullptr;
        }
        if (name == "ASSERT") {
            Value* condition = expression(*e.args[0]);
            BasicBlock* broken = newBlock("broken");
            BasicBlock* held = newBlock("held");
            builder.CreateCondBr(condition, held, broken);
            builder.SetInsertPoint(broken);
            Value* message = e.args.size() == 2 ? expression(*e.args[1]) : constantText("");
            callRuntime("axms_assert_failed", {line, message});
            if (e.args.size() == 2) discard(*e.args[1], message);
            raise();
            builder.SetInsertPoint(held);
            return nullptr;
        }
        if (name == "INPUT") {
            Value* prompt = e.args.empty() ? constantText("") : expression(*e.args[0]);
            Value* result = runtime("axms_input", builder.getPtrTy(), {prompt, line});
            check();
            if (!e.args.empty()) discard(*e.args[0], prompt);
            return result;
        }
        if (name == "MATCH" || name == "FIND" || name == "GROUPS" || name == "REPLACE") {
            std::vector<Value*> values;
            for (const auto& arg : e.args) values.push_back(expression(*arg));
            std::vector<Value*> args = values;
            args.push_back(line);
            const std::string function = name == "MATCH"    ? "axms_regex_match"
                                         : name == "FIND"   ? "axms_regex_find"
                                         : name == "GROUPS" ? "axms_regex_groups"
                                                            : "axms_regex_replace";
            Value* result = runtime(function,
                                    name == "MATCH" ? builder.getInt32Ty()
                                                    : static_cast<llvm::Type*>(builder.getPtrTy()),
                                    args);
            check();
            if (name == "MATCH") result = builder.CreateICmpNE(result, builder.getInt32(0));
            for (size_t i = 0; i < values.size(); ++i) discard(*e.args[i], values[i]);
            return result;
        }

        if (name == "SHUFFLE") {
            Path path = prepare(*e.args[0]);
            callRuntime("axms_list_shuffle", {walk(path)});
            finish(path);
            return nullptr;
        }

        std::vector<Value*> v;
        for (const auto& arg : e.args) v.push_back(expression(*arg));
        const Type first = e.args.empty() ? Type() : e.args[0]->type;

        if (name == "SEED") {
            callRuntime("axms_seed", {v[0]});
            return nullptr;
        }
        if (name == "RANDOM_BOOL")
            return builder.CreateICmpNE(
                runtime("axms_random_bool", builder.getInt32Ty(), {}), builder.getInt32(0));
        if (name == "CHANCE")
            return builder.CreateICmpNE(
                runtime("axms_chance", builder.getInt32Ty(), {v[0]}), builder.getInt32(0));
        if (name == "RANDOM_FLOAT") {
            Value* result;
            if (v.empty()) {
                result = runtime("axms_random_float", real, {});
            } else {
                result = runtime("axms_random_range", real,
                                 {builder.CreateFPCast(v[0], real),
                                  builder.CreateFPCast(v[1], real), line});
                check();
            }
            return builder.CreateFPCast(result, typeOf(e.type));
        }
        if (name == "RANDOM") {
            Value* result = runtime("axms_random", wide,
                                    {widen(v[0], e.type), widen(v[1], e.type),
                                     builder.getInt32(isSigned(e.type)), line});
            check();
            return builder.CreateTrunc(result, typeOf(e.type));
        }
        if (name == "CHOICE" && first == Type::Str) {
            Value* result = runtime("axms_str_choice", builder.getInt8Ty(), {v[0], line});
            check();
            discard(*e.args[0], v[0]);
            return result;
        }
        if (name == "CHOICE") {
            Value* address = runtime("axms_list_choice", builder.getPtrTy(), {v[0], line});
            check();
            // a copy: the list may be a temporary
            Value* result = clone(builder.CreateLoad(typeOf(e.type), address), e.type);
            discard(*e.args[0], v[0]);
            return result;
        }
        if (name == "SAMPLE") {
            Value* result = runtime("axms_list_sample", builder.getPtrTy(), {v[0], v[1], line});
            check();
            discard(*e.args[0], v[0]);
            return result;
        }

        const bool floating = isFloating(first);
        Value* zero = llvm::Constant::getNullValue(v[0]->getType());
        if (name == "ABS") {
            if (isUnsigned(first)) return v[0];
            if (floating)
                return builder.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, v[0]);
            // 0 - x only overflows for the smallest value, which is negative
            Value* negative = builder.CreateICmpSLT(v[0], zero);
            Value* flipped = arithmetic("-", zero,
                                        builder.CreateSelect(negative, v[0], zero),
                                        first, e.line);
            return builder.CreateSelect(negative, flipped, v[0]);
        }
        if (name == "SIGN") {
            Value* above = greater(v[0], zero, first);
            Value* below = greater(zero, v[0], first);
            return builder.CreateSub(builder.CreateZExt(above, wide),
                                     builder.CreateZExt(below, wide));
        }
        if (name == "MIN")
            return orNan(builder.CreateSelect(greater(v[0], v[1], first), v[1], v[0]), v, first);
        if (name == "MAX")
            return orNan(builder.CreateSelect(greater(v[1], v[0], first), v[1], v[0]), v, first);
        if (name == "CLAMP") {
            failIf(greater(v[1], v[2], first), e.line, "CLAMP() low is above high");
            Value* low = builder.CreateSelect(greater(v[1], v[0], first), v[1], v[0]);
            return orNan(builder.CreateSelect(greater(low, v[2], first), v[2], low), v, first);
        }
        if (name == "GCD" || name == "LCM" || (name == "POW" && !floating)) {
            const std::string function = name == "GCD" ? "axms_gcd"
                                         : name == "LCM" ? "axms_lcm" : "axms_pow_int";
            Value* result = runtime(function, wide,
                                    {widen(v[0], first), widen(v[1], first), largest(first),
                                     builder.getInt32(isSigned(first)), line});
            check();
            return builder.CreateTrunc(result, typeOf(e.type));
        }

        // the rest work on FLOAT
        std::vector<Value*> args;
        for (Value* value : v) args.push_back(builder.CreateFPCast(value, real));
        std::string function = "axms_math_";
        for (char c : name) function += static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        const bool fails = name == "SQRT" || name == "ASIN" || name == "ACOS" ||
                           name == "LOG" || name == "LOG2" || name == "LOG10";
        if (fails) args.push_back(line);
        Value* result = runtime(function, real, args);
        if (fails) check();
        return builder.CreateFPCast(result, typeOf(e.type));
    }

    // x == NULL and x != NULL
    Value* nullTest(const Expr& e) {
        const bool leftNull = e.args[0]->kind == Expr::Kind::Null;
        const Expr& other = *e.args[leftNull ? 1 : 0];
        Value* value = expression(other);
        Value* has = builder.CreateExtractValue(value, 0);
        discard(other, value);
        return e.text == "!=" ? has : builder.CreateNot(has);
    }

    Value* unary(const Expr& e) {
        const Expr& operand = *e.args[0];
        if (e.text == "-" && operand.kind == Expr::Kind::Int)
            return llvm::ConstantInt::get(typeOf(e.type),
                                          0 - std::stoull(operand.text));
        Value* value = expression(operand);
        if (e.text == "NOT" || e.text == "~") return builder.CreateNot(value);
        if (isFloating(e.type)) return builder.CreateFNeg(value);
        return arithmetic("-", llvm::ConstantInt::get(value->getType(), 0), value,
                          e.type, e.line);
    }

    // a ?? b: the result is a new value that the receiver owns
    Value* coalesce(const Expr& e) {
        const Expr& a = *e.args[0];
        if (!a.type.nullable) return owned(a, e.type);
        Value* left = expression(a);
        if (temporary(a)) unhold(left);  // handed over to the result, or empty

        BasicBlock* some = newBlock("some");
        BasicBlock* none = newBlock("none");
        BasicBlock* end = newBlock("endcoalesce");
        builder.CreateCondBr(builder.CreateExtractValue(left, 0), some, none);

        builder.SetInsertPoint(some);
        Value* inner = builder.CreateExtractValue(left, 1);
        if (!temporary(a)) inner = clone(inner, a.type.notNull());
        if (e.type.nullable) inner = temporary(a) ? left : builder.CreateInsertValue(left, inner, 1);
        BasicBlock* someEnd = builder.GetInsertBlock();
        builder.CreateBr(end);

        builder.SetInsertPoint(none);
        Value* other = owned(*e.args[1], e.type);
        BasicBlock* noneEnd = builder.GetInsertBlock();
        builder.CreateBr(end);

        builder.SetInsertPoint(end);
        llvm::PHINode* result = builder.CreatePHI(typeOf(e.type), 2);
        result->addIncoming(inner, someEnd);
        result->addIncoming(other, noneEnd);
        return result;
    }

    Value* binary(const Expr& e) {
        const std::string& op = e.text;
        if (op == "??") return coalesce(e);
        if (op == "AND" || op == "OR") return logic(e);
        if (e.args[0]->kind == Expr::Kind::Null || e.args[1]->kind == Expr::Kind::Null)
            return nullTest(e);

        Value* a = expression(*e.args[0]);
        Value* b = expression(*e.args[1]);
        if (e.type == Type::Str) {  // text + text
            Value* joined = concat(a, b);
            discard(*e.args[0], a);
            discard(*e.args[1], b);
            return joined;
        }
        using P = llvm::CmpInst::Predicate;
        const Type type = e.args[0]->type;
        if (type.managed()) return compareHeap(e, a, b);
        const bool real = isFloating(type);
        const bool u = isUnsigned(type) || type == Type::Char;
        const auto pick = [&](P f, P s, P us) { return real ? f : u ? us : s; };
        if (op == "==") return builder.CreateCmp(real ? P::FCMP_OEQ : P::ICMP_EQ, a, b);
        if (op == "!=") return builder.CreateCmp(real ? P::FCMP_UNE : P::ICMP_NE, a, b);
        if (op == "<") return builder.CreateCmp(pick(P::FCMP_OLT, P::ICMP_SLT, P::ICMP_ULT), a, b);
        if (op == ">") return builder.CreateCmp(pick(P::FCMP_OGT, P::ICMP_SGT, P::ICMP_UGT), a, b);
        if (op == "<=") return builder.CreateCmp(pick(P::FCMP_OLE, P::ICMP_SLE, P::ICMP_ULE), a, b);
        if (op == ">=") return builder.CreateCmp(pick(P::FCMP_OGE, P::ICMP_SGE, P::ICMP_UGE), a, b);
        return arithmetic(op, a, b, e.type, e.line);
    }

    // AND / OR skip the right side when the left side already decides
    Value* logic(const Expr& e) {
        const bool isAnd = e.text == "AND";
        Value* left = expression(*e.args[0]);
        BasicBlock* from = builder.GetInsertBlock();
        BasicBlock* right = newBlock("right");
        BasicBlock* end = newBlock("endlogic");
        builder.CreateCondBr(left, isAnd ? right : end, isAnd ? end : right);

        builder.SetInsertPoint(right);
        Value* other = expression(*e.args[1]);
        BasicBlock* rightEnd = builder.GetInsertBlock();
        builder.CreateBr(end);

        builder.SetInsertPoint(end);
        llvm::PHINode* result = builder.CreatePHI(builder.getInt1Ty(), 2);
        result->addIncoming(builder.getInt1(!isAnd), from);
        result->addIncoming(other, rightEnd);
        return result;
    }

    Value* arithmetic(const std::string& op, Value* a, Value* b, Type type, int line) {
        if (op == "&") return builder.CreateAnd(a, b);
        if (op == "|") return builder.CreateOr(a, b);
        if (op == "^") return builder.CreateXor(a, b);
        if (op == "<<" || op == ">>") {
            // a negative count is a huge unsigned number, so one test is enough
            failIf(builder.CreateICmpUGE(b, llvm::ConstantInt::get(b->getType(), bitsOf(type))),
                   line, "Shift count out of range");
            if (op == "<<") return builder.CreateShl(a, b);  // high bits are dropped
            return isUnsigned(type) ? builder.CreateLShr(a, b) : builder.CreateAShr(a, b);
        }
        if (isFloating(type)) {
            if (op == "**") return builder.CreateBinaryIntrinsic(llvm::Intrinsic::pow, a, b);
            if (op == "+") return builder.CreateFAdd(a, b);
            if (op == "-") return builder.CreateFSub(a, b);
            if (op == "*") return builder.CreateFMul(a, b);
            failIf(builder.CreateFCmpOEQ(b, llvm::ConstantFP::get(b->getType(), 0.0)),
                   line, "Division by zero");
            return op == "/" ? builder.CreateFDiv(a, b) : builder.CreateFRem(a, b);
        }

        const bool u = isUnsigned(type);
        if (op == "**") {
            const auto widen = [&](Value* x) {
                return u ? builder.CreateZExt(x, builder.getInt64Ty())
                         : builder.CreateSExt(x, builder.getInt64Ty());
            };
            Value* result = runtime("axms_pow_int", builder.getInt64Ty(),
                                    {widen(a), widen(b), largest(type),
                                     builder.getInt32(!u), builder.getInt32(line)});
            check();
            return builder.CreateTrunc(result, a->getType());
        }
        const std::string overflowed = std::string(typeName(type)) + " overflow";
        if (op == "/" || op == "%") {
            failIf(builder.CreateICmpEQ(b, llvm::ConstantInt::get(b->getType(), 0)),
                   line, "Division by zero");
            if (u) return op == "/" ? builder.CreateUDiv(a, b) : builder.CreateURem(a, b);
            Value* smallest = llvm::ConstantInt::get(
                context, llvm::APInt::getSignedMinValue(bitsOf(type)));
            failIf(builder.CreateAnd(
                       builder.CreateICmpEQ(a, smallest),
                       builder.CreateICmpEQ(b, llvm::ConstantInt::getSigned(b->getType(), -1))),
                   line, overflowed);
            return op == "/" ? builder.CreateSDiv(a, b) : builder.CreateSRem(a, b);
        }

        namespace I = llvm::Intrinsic;
        const I::ID id =
            op == "+" ? (u ? I::uadd_with_overflow : I::sadd_with_overflow)
            : op == "-" ? (u ? I::usub_with_overflow : I::ssub_with_overflow)
                        : (u ? I::umul_with_overflow : I::smul_with_overflow);
        Value* pair = builder.CreateBinaryIntrinsic(id, a, b);
        failIf(builder.CreateExtractValue(pair, 1), line, overflowed);
        return builder.CreateExtractValue(pair, 0);
    }

    // INT8(x), UINT32(x), FLOAT(x) ... stops the program if x does not fit
    Value* convert(Value* value, Type from, Type to, int line) {
        llvm::Type* target = typeOf(to);
        if (isFloating(to)) {
            if (isSigned(from)) return builder.CreateSIToFP(value, target);
            if (isUnsigned(from)) return builder.CreateUIToFP(value, target);
            Value* result = builder.CreateFPCast(value, target);
            if (to == Type::Float32 && from == Type::Float64) {
                const auto infinite = [&](Value* x) {
                    return builder.CreateFCmpOEQ(
                        builder.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, x),
                        llvm::ConstantFP::getInfinity(x->getType()));
                };
                failIf(builder.CreateAnd(infinite(result), builder.CreateNot(infinite(value))),
                       line, "value does not fit in FLOAT32");
            }
            return result;
        }

        const std::string message =
            std::string("value does not fit in ") + typeName(to);
        const int bits = bitsOf(to);
        if (isFloating(from)) {
            llvm::Type* real = builder.getDoubleTy();
            Value* whole = builder.CreateUnaryIntrinsic(
                llvm::Intrinsic::trunc, builder.CreateFPExt(value, real));
            const double limit = std::ldexp(1.0, isSigned(to) ? bits - 1 : bits);
            const double lowest = isSigned(to) ? -limit : 0.0;
            Value* fits = builder.CreateAnd(
                builder.CreateFCmpOGE(whole, llvm::ConstantFP::get(real, lowest)),
                builder.CreateFCmpOLT(whole, llvm::ConstantFP::get(real, limit)));
            failIf(builder.CreateNot(fits), line, message);
            return isSigned(to) ? builder.CreateFPToSI(value, target)
                                : builder.CreateFPToUI(value, target);
        }

        // compare in 128 bits, where every integer type fits
        llvm::Type* wide = builder.getInt128Ty();
        Value* number = isSigned(from) ? builder.CreateSExt(value, wide)
                                       : builder.CreateZExt(value, wide);
        const llvm::APInt low = isSigned(to)
            ? llvm::APInt::getSignedMinValue(bits).sext(128)
            : llvm::APInt(128, 0);
        const llvm::APInt high = isSigned(to)
            ? llvm::APInt::getSignedMaxValue(bits).sext(128)
            : llvm::APInt::getMaxValue(bits).zext(128);
        failIf(builder.CreateOr(
                   builder.CreateICmpSLT(number, llvm::ConstantInt::get(context, low)),
                   builder.CreateICmpSGT(number, llvm::ConstantInt::get(context, high))),
               line, message);
        return builder.CreateTrunc(number, target);
    }

    // STR(x), written the same way SAY prints it
    Value* toText(Value* value, Type from) {
        if (from.isList() || from.isDict())
            return runtime("axms_to_text", builder.getPtrTy(),
                           {value, constantText(describe(from))});
        if (from.isEnum())
            return runtime("axms_enum_text", builder.getPtrTy(),
                           {value, constantText(describe(from))});
        std::string name = "axms_str_from_";
        if (isSigned(from)) {
            name += "int";
            value = builder.CreateSExt(value, builder.getInt64Ty());
        } else if (isUnsigned(from)) {
            name += "uint";
            value = builder.CreateZExt(value, builder.getInt64Ty());
        } else if (isFloating(from)) {
            name += from == Type::Float32 ? "float32" : "float";
            value = builder.CreateFPCast(value, builder.getDoubleTy());
        } else {
            name += from == Type::Bool ? "bool" : "char";
            value = builder.CreateZExt(value, builder.getInt32Ty());
        }
        return runtime(name, builder.getPtrTy(), {value});
    }

    // INT("42"), FLOAT("2.5"): stops the program when the text is not a number
    Value* parseNumber(const Expr& argument, Type target, int line) {
        Value* text = expression(argument);
        const char* name = isFloating(target) ? "axms_str_to_float"
                           : isUnsigned(target) ? "axms_str_to_uint"
                                                : "axms_str_to_int";
        llvm::Type* wide = isFloating(target) ? builder.getDoubleTy()
                                              : static_cast<llvm::Type*>(builder.getInt64Ty());
        Value* number = runtime(name, wide, {text, builder.getInt32(line)});
        check();
        discard(argument, text);
        const Type from = isFloating(target) ? Type::Float64
                          : isUnsigned(target) ? Type::UInt64 : Type::Int64;
        return convert(number, from, target, line);
    }

    // CHAR(65): ASCII 1 to 127
    Value* toChar(Value* value, Type from, int line) {
        Value* wide = isSigned(from) ? builder.CreateSExt(value, builder.getInt64Ty())
                                     : builder.CreateZExt(value, builder.getInt64Ty());
        failIf(builder.CreateICmpUGT(builder.CreateSub(wide, builder.getInt64(1)),
                                     builder.getInt64(126)),
               line, "value does not fit in CHAR");
        return builder.CreateTrunc(wide, builder.getInt8Ty());
    }

    Value* call(const Expr& e) {
        if (e.text == "SLEEP") {
            callRuntime("axms_sleep", {expression(*e.args[0])});
            return nullptr;
        }
        const Type target = typeFromName(e.text);
        if (target != Type::Void) {
            const Expr& argument = *e.args[0];
            const Type from = argument.type;
            if (from == Type::Str) return parseNumber(argument, target, e.line);
            if (target == Type::Str && e.args.size() == 2) {
                Value* number = builder.CreateFPCast(expression(argument), builder.getDoubleTy());
                Value* digits = expression(*e.args[1]);
                Value* text = runtime("axms_str_format", builder.getPtrTy(),
                                      {number, digits, builder.getInt32(e.line)});
                check();
                return text;
            }
            Value* value = expression(argument);
            Value* result;
            if (target == Type::Str) result = toText(value, from);
            else if (target == Type::Char) result = toChar(value, from, e.line);
            // a CHAR is converted like its ASCII code
            else result = convert(value, from == Type::Char ? Type(Type::UInt8)
                                         : from.isEnum()  ? Type(Type::Int32)
                                                          : from,
                                  target, e.line);
            discard(argument, value);
            return result;
        }

        if (e.builtin) return builtin(e);

        // every argument is the callee's own copy
        const Task& task = *signatures.at(e.text);
        std::vector<Value*> args(task.params.size(), nullptr);
        // the values as written, then the defaults for the parameters left over
        for (size_t j = 0; j < e.args.size(); ++j) {
            const size_t i = e.slots.empty() ? j : e.slots[j];
            args[i] = owned(*e.args[j], task.params[i].type);
            hold(args[i], task.params[i].type);
        }
        for (size_t i = 0; i < task.params.size(); ++i) {
            if (args[i]) continue;
            globalsOnly = true;
            args[i] = owned(*task.params[i].value, task.params[i].type);
            globalsOnly = false;
            hold(args[i], task.params[i].type);
        }
        for (Value* arg : args) unhold(arg);
        Value* result = builder.CreateCall(tasks.at(e.text), args);
        check();
        return task.returnType == Type::Void ? nullptr : result;
    }
};

void optimize(llvm::Module& module) {
    llvm::LoopAnalysisManager loops;
    llvm::FunctionAnalysisManager functions;
    llvm::CGSCCAnalysisManager groups;
    llvm::ModuleAnalysisManager modules;
    llvm::PassBuilder passes;
    passes.registerModuleAnalyses(modules);
    passes.registerCGSCCAnalyses(groups);
    passes.registerFunctionAnalyses(functions);
    passes.registerLoopAnalyses(loops);
    passes.crossRegisterProxies(loops, functions, groups, modules);
    passes.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O2)
        .run(module, modules);
}

void writeObject(llvm::Module& module, const std::string& path) {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();

    const std::string triple = llvm::sys::getDefaultTargetTriple();
    std::string error;
    const llvm::Target* target = llvm::TargetRegistry::lookupTarget(triple, error);
    if (!target) throw std::runtime_error(error);

    std::unique_ptr<llvm::TargetMachine> machine(target->createTargetMachine(
        triple, "generic", "", llvm::TargetOptions(), llvm::Reloc::PIC_));
    module.setTargetTriple(triple);
    module.setDataLayout(machine->createDataLayout());
    optimize(module);

    std::error_code code;
    llvm::raw_fd_ostream out(path, code, llvm::sys::fs::OF_None);
    if (code) throw std::runtime_error("cannot write " + path + ": " + code.message());

#if LLVM_VERSION_MAJOR >= 18
    const auto fileType = llvm::CodeGenFileType::ObjectFile;
#else
    const auto fileType = llvm::CGFT_ObjectFile;  // name used before LLVM 18
#endif
    llvm::legacy::PassManager emitter;
    if (machine->addPassesToEmitFile(emitter, out, nullptr, fileType))
        throw std::runtime_error("this target cannot produce object files");
    emitter.run(module);
}

void link(const std::string& object, const std::string& output) {
    const auto linker = llvm::sys::findProgramByName("cc");
    if (!linker) throw std::runtime_error("linker 'cc' not found, install gcc or clang");

    // arguments are passed directly, no shell involved
    const std::vector<llvm::StringRef> args = {
        *linker, object, AXMS_RUNTIME_PATH, "-lm", "-o", output};
    std::string error;
    if (llvm::sys::ExecuteAndWait(*linker, args, std::nullopt, {}, 0, 0, &error) != 0)
        throw std::runtime_error("linking failed " + error);
}

}  // namespace

void compile(const Program& program, const std::string& outputPath, bool emitLlvm) {
    CodeGen generator;
    generator.generate(program);
    if (emitLlvm) {
        generator.module.print(llvm::outs(), nullptr);
        return;
    }

    llvm::SmallString<128> object;
    if (llvm::sys::fs::createTemporaryFile("axms", "o", object))
        throw std::runtime_error("cannot create a temporary file");
    const std::string path = object.str().str();
    try {
        writeObject(generator.module, path);
        link(path, outputPath);
    } catch (...) {
        llvm::sys::fs::remove(path);
        throw;
    }
    llvm::sys::fs::remove(path);
}