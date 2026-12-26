// SPDX-License-Identifier: MPL-2.0
#ifndef OMKTR_INSPECTION_H_
#define OMKTR_INSPECTION_H_

#include <string>
#include <vector>

struct Command;
struct DepNode;
class Evaluator;

int CompleteTargets(const char* filename);
int PrintCompletion(const char* shell);
void ReserveDiagnosticOutput();
void PrintTargets(Evaluator* ev);
int CheckCompatibility(std::vector<const DepNode*> pending);
bool ReadCompilerDependencies(const std::string& depfile,
                              const std::string& output,
                              std::vector<std::string>* inputs);
int QuerySubmake(const Command& command);
void SetRegeneration(bool required);
void InspectNode(const DepNode& node,
                 const char* reason,
                 const std::vector<Command>& commands,
                 const std::vector<std::string>& causes,
                 Evaluator* ev);
int FinishInspection();

#endif  // OMKTR_INSPECTION_H_
