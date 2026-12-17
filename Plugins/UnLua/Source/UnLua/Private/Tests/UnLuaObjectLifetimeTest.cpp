#include "LuaCore.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
#include "LuaEnv.h"
#include "Misc/AutomationTest.h"
#include "UObject/GarbageCollection.h"
#include "UObject/Package.h"
#include "Curves/CurveFloat.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FUnLuaObjectLifetimeTest, "UnLua.Lifetime.ObjectFinalizer",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FUnLuaObjectLifetimeTest::RunTest(const FString&)
{
    UnLua::FLuaEnv Env;
    lua_State* L = Env.GetMainState();
    auto* Registry = Env.GetObjectRegistry();
    const int Base = lua_gettop(L);
    UObject* Live = GetTransientPackage();

    // Force a replacement before the evicted wrapper runs its finalizer.
    Registry->Push(L, Live);
    if (!TestTrue(TEXT("live wrapper"), GetLiveUObjectForGC(L, -1) == Live))
        return false;
    lua_getfield(L, LUA_REGISTRYINDEX, "UnLua_ObjectMap");
    lua_pushlightuserdata(L, Live);
    lua_pushnil(L);
    lua_rawset(L, -3);
    lua_pop(L, 1);
    Registry->Push(L, Live);
    TestFalse(TEXT("wrapper was replaced"), lua_rawequal(L, -1, -2) != 0);
    lua_remove(L, -2);
    lua_gc(L, LUA_GCCOLLECT, 0);
    Registry->NotifyUObjectDeleted(Live);
    TestNull(TEXT("old finalizer did not remove new binding"), GetLiveUObjectForGC(L, -1));
    TestNull(TEXT("unbound wrapper cannot be read"), UnLua::GetUObject(L, -1));
    lua_pop(L, 1);

    // An address alone cannot authorize finalization of a different identity.
    PushObjectCore(L, Live);
    *static_cast<void**>(lua_touserdata(L, -1)) = reinterpret_cast<void*>(UPTRINT(0x170));
    TestNull(TEXT("arbitrary address is never probed by finalizer"), GetLiveUObjectForGC(L, -1));
    TestNull(TEXT("arbitrary address is never exposed to Lua"), UnLua::GetUObject(L, -1));
    lua_newtable(L);
    lua_pushvalue(L, -2);
    lua_setfield(L, -2, "Object");
    TestNull(TEXT("instance table validates its original identity"), UnLua::GetUObject(L, -1));
    lua_pop(L, 2);
    lua_gc(L, LUA_GCCOLLECT, 0);

    // A property array may retain a wrapper that isn't the registry's weak value.
    UObject* Ephemeral = NewObject<UCurveFloat>(GetTransientPackage());
    FWeakObjectPtr Weak(Ephemeral);
    PushObjectCore(L, Ephemeral);
    if (!TestTrue(TEXT("detached wrapper created"), GetLiveUObjectForGC(L, -1) == Ephemeral))
        return false;
    Ephemeral = nullptr;
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS, true);
    TestFalse(TEXT("Lua did not root the UE object"), Weak.IsValid());
    TestNull(TEXT("expired wrapper cannot release another identity"), GetLiveUObjectForGC(L, -1));
    TestNull(TEXT("expired wrapper cannot be read"), UnLua::GetUObject(L, -1));
    lua_settop(L, Base);
    lua_gc(L, LUA_GCCOLLECT, 0);
    TestEqual(TEXT("balanced Lua stack"), lua_gettop(L), Base);
    return true;
}
#endif
