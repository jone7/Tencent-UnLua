// Tencent is pleased to support the open source community by making UnLua available.
// 
// Copyright (C) 2019 THL A29 Limited, a Tencent company. All rights reserved.
//
// Licensed under the MIT License (the "License"); 
// you may not use this file except in compliance with the License. You may obtain a copy of the License at
//
// http://opensource.org/licenses/MIT
//
// Unless required by applicable law or agreed to in writing, 
// software distributed under the License is distributed on an "AS IS" BASIS, 
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. 
// See the License for the specific language governing permissions and limitations under the License.

#include "ObjectRegistry.h"
#include "LowLevel.h"
#include "LuaEnv.h"
#include "UnLuaDelegates.h"

namespace UnLua
{
    static const char* REGISTRY_KEY = "UnLua_ObjectMap";
    static const char* MANUAL_REF_PROXY_MAP = "UnLua_ManualRefProxyMap";

    static int ReleaseSharedPtr(lua_State* L)
    {
        const auto Ptr = (TSharedPtr<void>*)lua_touserdata(L, 1);
        Ptr->Reset();
        return 0;
    }

    static int ReleaseManualRef(lua_State* L)
    {
        auto& Env = FLuaEnv::FindEnvChecked(L);
        const auto Proxy = (FManualRefProxy*)lua_touserdata(L, 1);
        const auto Object = Proxy->Object.Get();
        if (!Object)
            return 0;

        lua_getfield(L, LUA_REGISTRYINDEX, MANUAL_REF_PROXY_MAP);
        lua_pushlightuserdata(L, Object);
        if (lua_rawget(L, -2) == LUA_TNIL)
            Env.RemoveManualObjectReference(Object);
        return 0;
    }

    FObjectRegistry::FObjectRegistry(FLuaEnv* Env)
        : Env(Env)
    {
        const auto L = Env->GetMainState();

        lua_pushstring(L, REGISTRY_KEY);
        LowLevel::CreateWeakValueTable(L);
        lua_rawset(L, LUA_REGISTRYINDEX);

        lua_pushstring(L, MANUAL_REF_PROXY_MAP);
        LowLevel::CreateWeakValueTable(L);
        lua_rawset(L, LUA_REGISTRYINDEX);
        
        luaL_newmetatable(L, "TSharedPtr");
        lua_pushstring(L, "__gc");
        lua_pushcfunction(L, ReleaseSharedPtr);
        lua_rawset(L, -3);

        luaL_newmetatable(L, "UnLuaManualRefProxy");
        lua_pushstring(L, "__gc");
        lua_pushcfunction(L, ReleaseManualRef);
        lua_rawset(L, -3);

        lua_pop(L, 2);
    }

    void FObjectRegistry::NotifyUObjectDeleted(UObject* Object)
    {
        Unbind(Object);
    }

    void FObjectRegistry::NotifyUObjectLuaGC(UObject* Object, const void* Wrapper)
    {
        // A weak value can disappear and be pushed again before its old __gc runs.
        // Only the wrapper that still owns this registration may release it.
        const FObjectRef* Entry = ObjectRefs.Find(Object);
        if (!Wrapper || !Entry || Entry->Wrapper != Wrapper || Entry->LuaRef != LUA_NOREF)
            return;
        ObjectRefs.Remove(Object);
        Env->AutoObjectReference.Remove(Object);
    }

    void FObjectRegistry::Push(lua_State* L, UObject* Object)
    {
        if (!Object)
        {
            lua_pushnil(L);
            return;
        }

        // avoid invalid ptrs in containers from lua
        if (!UnLua::IsUObjectValid(Object))
        {
            luaL_error(L, "attempt to read invalid uobject ptr from lua, maybe from containers like TArray.");
            return;
        }

        lua_getfield(L, LUA_REGISTRYINDEX, REGISTRY_KEY);
        lua_pushlightuserdata(L, Object);
        const auto Type = lua_rawget(L, -2);
        if (Type == LUA_TNIL)
        {
            lua_pop(L, 1);
            PushObjectCore(L, Object);
            lua_pushlightuserdata(L, Object);
            lua_pushvalue(L, -2);
            lua_rawset(L, -4);
            if (const void* Wrapper = lua_touserdata(L, -1))
                ObjectRefs.Add(Object, FObjectRef{LUA_NOREF, Wrapper});
        }
        lua_remove(L, -2);
    }

    int FObjectRegistry::Bind(UObject* Object)
    {
        if (const auto Exists = ObjectRefs.Find(Object))
        {
            if (Exists->LuaRef != LUA_NOREF)
                return Exists->LuaRef;
        }

        const auto L = Env->GetMainState();

        int OldTop = lua_gettop(L);

        lua_getfield(L, LUA_REGISTRYINDEX, REGISTRY_KEY);
        lua_pushlightuserdata(L, Object);
        lua_newtable(L); // create a Lua table ('INSTANCE')
        PushObjectCore(L, Object); // push UObject ('RAW_UOBJECT')
        const void* Wrapper = lua_touserdata(L, -1);
        lua_pushstring(L, "Object");
        lua_pushvalue(L, -2);
        lua_rawset(L, -4); // INSTANCE.Object = RAW_UOBJECT

        // in some case may occur module or object metatable can 
        // not be found problem
        const auto Class = Object->IsA<UClass>() ? static_cast<UClass*>(Object) : Object->GetClass();
        const auto ClassBoundRef = Env->GetManager()->GetBoundRef(Class);
        int32 TypeModule = lua_rawgeti(L, LUA_REGISTRYINDEX, ClassBoundRef); // push the required module/table ('REQUIRED_MODULE') to the top of the stack
        int32 TypeMetatable = lua_getmetatable(L, -2); // get the metatable ('METATABLE_UOBJECT') of 'RAW_UOBJECT' 
        if (TypeModule != LUA_TTABLE || TypeMetatable == LUA_TNIL)
        {
            lua_pop(L, lua_gettop(L) - OldTop);
            return LUA_REFNIL;
        }

#if ENABLE_CALL_OVERRIDDEN_FUNCTION
        lua_pushstring(L, "Overridden");
        lua_pushvalue(L, -2);
        lua_rawset(L, -4);
#endif
        lua_setmetatable(L, -2); // REQUIRED_MODULE.metatable = METATABLE_UOBJECT
        lua_setmetatable(L, -3); // INSTANCE.metatable = REQUIRED_MODULE
        lua_pop(L, 1);

        lua_pushvalue(L, -1);
        const auto Ret = luaL_ref(L, LUA_REGISTRYINDEX);
        ObjectRefs.Add(Object, FObjectRef{Ret, Wrapper});

        FUnLuaDelegates::OnObjectBinded.Broadcast(Object); // 'INSTANCE' is on the top of stack now

        lua_rawset(L, -3);
        lua_pop(L, 1);
        return Ret;
    }

    bool FObjectRegistry::IsBound(const UObject* Object) const
    {
        const auto Exists = ObjectRefs.Find(Object);
        return Exists && Exists->LuaRef != LUA_NOREF;
    }

    int FObjectRegistry::GetBoundRef(const UObject* Object) const
    {
        const auto Ref = ObjectRefs.Find(Object);
        if (Ref)
            return Ref->LuaRef;
        return LUA_NOREF;
    }

    void FObjectRegistry::Unbind(UObject* Object)
    {
        FObjectRef Entry;
        if (!ObjectRefs.RemoveAndCopyValue(Object, Entry))
            return;

        const auto L = Env->GetMainState();
        const auto Top = lua_gettop(L);
        RemoveFromObjectMapAndPushToStack(Object);

        if (Entry.LuaRef == LUA_NOREF)
        {
            if (lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                return;
            }
            void* Userdata = lua_touserdata(L, -1);
            if (Userdata && Userdata == Entry.Wrapper)
                *static_cast<void**>(Userdata) = const_cast<UObject*>(LowLevel::ReleasedPtr);
            lua_settop(L, Top);
            return;
        }

        check(lua_istable(L, -1));
        luaL_unref(L, LUA_REGISTRYINDEX, Entry.LuaRef);
        FUnLuaDelegates::OnObjectUnbinded.Broadcast(Object); // object instance ('INSTANCE') is on the top of stack now

        lua_pushstring(L, "Object");
        lua_rawget(L, -2);
        void* Userdata = lua_touserdata(L, -1);
        if (Userdata && Userdata == Entry.Wrapper)
            *static_cast<void**>(Userdata) = const_cast<UObject*>(LowLevel::ReleasedPtr);

        lua_settop(L, Top);
    }

    void FObjectRegistry::AddManualRef(lua_State* L, UObject* Object)
    {
        lua_getfield(L, LUA_REGISTRYINDEX, MANUAL_REF_PROXY_MAP);
        lua_pushlightuserdata(L, Object);
        if (lua_rawget(L, -2) == LUA_TNIL)
        {
            lua_pop(L, 1);
            Env->AddManualObjectReference(Object);
            auto Ptr = lua_newuserdata(L, sizeof(FManualRefProxy));
            auto Proxy = new(Ptr)FManualRefProxy;
            Proxy->Object = Object;
            luaL_getmetatable(L, "UnLuaManualRefProxy");
            lua_setmetatable(L, -2);
            lua_pushlightuserdata(L, Object);
            lua_pushvalue(L, -2);
            lua_rawset(L, -4);
        }
        lua_remove(L, -2);
    }

    void FObjectRegistry::RemoveManualRef(UObject* Object)
    {
        const auto L = Env->GetMainState();
        lua_getfield(L, LUA_REGISTRYINDEX, MANUAL_REF_PROXY_MAP);
        lua_pushlightuserdata(L, Object);
        lua_pushnil(L);
        lua_rawset(L, -3);
        lua_pop(L, 1);
        Env->RemoveManualObjectReference(Object);
    }

    void FObjectRegistry::RemoveFromObjectMapAndPushToStack(UObject* Object)
    {
        const auto L = Env->GetMainState();
        lua_getfield(L, LUA_REGISTRYINDEX, REGISTRY_KEY);
        lua_pushlightuserdata(L, Object);
        lua_rawget(L, -2);
        lua_pushlightuserdata(L, Object);
        lua_pushnil(L);
        lua_rawset(L, -4);
        lua_remove(L, -2);
    }
}
