#include "business_db_manager.h"
#include <cassert>
#include <iostream>

int main()
{
    BusinessDBManager db;
    assert(db.open(":memory:"));
    const std::string plan = "plan-A";
    db.setPlanProvider([&] { return plan; });
    assert(db.workflowStage(plan) == "PRE_WORK");
    assert(db.countTask(plan,true,false) == 0);
    assert(!db.allowsStage(plan,"MONITORING"));
    int person = db.createTask("people", "registration", "p");
    int tool = db.createTask("equipment", "equipment_registration", "t");
    assert(person > 0 && tool > 0 && db.updateTask(person,1,0,0));
    assert(db.countTask(plan,true,false) == 0 && !db.allowsStage(plan,"MONITORING"));
    assert(db.updateTask(tool,1,0,0));
    assert(db.saveWorkflowStage(plan,"MONITORING") && db.workflowStage(plan) == "MONITORING");
    assert(db.saveWorkflowStage(plan,"PRE_WORK"));
    const int second = db.createTask("recount","registration","p2");
    assert(db.countTask(plan,true,true) == person);
    assert(db.updateTask(second,2,0,0));
    person = second;
    assert(db.countTask(plan,true,true) == second && db.countTask(plan,false,true) == tool);
    assert(db.saveWorkflowStage(plan,"MONITORING"));
    assert(!db.allowsStage(plan,"CHECKOUT"));
    assert(db.saveWorkflowStage(plan,"POST_WORK") && db.workflowStage(plan) == "POST_WORK");
    assert(db.countTask(plan,true,true) == person && db.countTask(plan,false,true) == tool);
    assert(db.updateTask(person,2,2,1));
    assert(db.countTask(plan,false,false) < 0 && db.countTask(plan,true,false) < 0);
    assert(db.saveWorkflowStage(plan,"MONITORING") && db.workflowStage(plan) == "MONITORING");
    assert(!db.saveWorkflowStage(plan,"PRE_WORK"));
    assert(db.saveWorkflowStage(plan,"POST_WORK"));
    assert(db.countTask(plan,true,true) == person && !db.allowsStage(plan,"CHECKOUT"));
    assert(db.updateTask(tool,1,1,1));
    assert(db.saveWorkflowStage(plan,"CHECKOUT") && db.workflowStage(plan) == "CHECKOUT");
    assert(db.saveWorkflowStage(plan,"MONITORING") && !db.allowsStage(plan,"PRE_WORK"));
    assert(db.saveWorkflowStage(plan,"POST_WORK") && db.allowsStage(plan,"CHECKOUT"));
    assert(db.workflowStage("other") == "PRE_WORK" && db.countTask("other",true,false) == 0);
    std::cout << "plan flow passed\n";
}
