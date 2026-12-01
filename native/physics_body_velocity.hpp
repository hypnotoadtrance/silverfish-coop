#pragma once

#include "weather_reflection.hpp"

#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/NameTypes.hpp>

namespace silverfish::physics_body
{
    namespace U = RC::Unreal;
    namespace reflection = silverfish::weather_reflection;

    class VelocityWriter
    {
    public:
        using Vector = std::array<double, 3>;

        explicit VelocityWriter(U::UObject* component)
            : body_(component),
              velocity_(component, STR("/Script/Engine.PrimitiveComponent:SetPhysicsLinearVelocity"),
                  3, parameter_size),
              spin_(component, STR("/Script/Engine.PrimitiveComponent:SetPhysicsAngularVelocityInDegrees"),
                  3, parameter_size)
        {
        }

        bool qualified()
        {
            constexpr auto vector = STR("/Script/CoreUObject.Vector");
            return velocity_.structure(STR("NewVel"), 0, sizeof(Vector), vector) &&
                spin_.structure(STR("NewAngVel"), 0, sizeof(Vector), vector) &&
                velocity_.set_bool(STR("bAddToCurrent"), 0x18, false) && spin_.set_bool(STR("bAddToCurrent"), 0x18, false) &&
                velocity_.param<U::FNameProperty>(STR("BoneName"), bone_offset, sizeof(U::FName)) &&
                spin_.param<U::FNameProperty>(STR("BoneName"), bone_offset, sizeof(U::FName));
        }

        bool apply(const Vector& linear, const Vector& angular)
        {
            auto* body = body_.Get();
            if (!body) return false;
            velocity_.copy_at(0, linear);
            velocity_.copy_at(bone_offset, U::FName{});
            spin_.copy_at(0, angular);
            spin_.copy_at(bone_offset, U::FName{});
            velocity_.invoke(body);
            if (body_.Get() != body) return false;
            spin_.invoke(body);
            return body_.Get() == body;
        }

    private:
        static constexpr std::size_t bone_offset = 0x1c;
        static constexpr std::size_t parameter_size = bone_offset + sizeof(U::FName);
        U::FWeakObjectPtr body_;
        reflection::Call velocity_, spin_;
    };
}
