// SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <string>
#include <vector>

#include "gemmi/cifdoc.hpp"
#include "gemmi/model.hpp"
#include "gemmi/symmetry.hpp"

#include "../common/UnitCell.h"

class Logger;

// A model file says two kinds of things: what the molecule is, and where the file came from. The second kind is
// true of the input model only - the entry it was deposited as, the crystal and the experiment it was measured in,
// the refinement that made it - and a file rugnux writes after placing or refining that model against other data
// must not repeat it as its own: a reader (pdb_extract, a deposition, a person) takes the R factors in a model
// file for the R factors of that file. So `st` is left with
//  - the molecule: chains, residues, atoms, entities with their sequences and database references, LINK/SSBOND,
//    cis peptides, modified residues, helices and sheets, NCS operators, the classification (HEADER), and the TLS
//    group definitions (the refinement reads them, and writes back the ones it refined);
//  - `record` as its metadata: what the programs writing the file state about their own work - the method of the
//    experiment the data are of (its first experiment's, written as _exptl.method and EXPDTA), the software, and for a
//    refined model the statistics of its refinement (RugnuxModelRecord, rugnux/Rugnux.h);
// and loses the input's refinement statistics and software, its experiment, crystal and reflection statistics, how it
// was solved and from what, its resolution, its authors, entry ID (the data block is named `model`) and deposition
// date, Z, every REMARK a PDB file was read with, and the biological assemblies, whose operators are in the input's
// frame and not the one the model was placed in. The title and the free-text keywords go as well: they are the
// depositors' description of the entry, and name its experiment (a beamline, a resolution, a temperature) as readily
// as its molecule.
void SetModelRecord(gemmi::Structure &st, gemmi::Metadata record = {});

// The method of an experiment in the PDBx dictionary's words (_exptl.method, EXPDTA), by the kind of its source.
std::string ExperimentMethod(bool electrons);

// The record of a written model: gemmi's metadata (SetModelRecord), and what that has no place for.
struct ModelRecord : gemmi::Metadata {
    ModelRecord() = default;
    ModelRecord(gemmi::Metadata metadata) : gemmi::Metadata(std::move(metadata)) {}

    // The domains of a refinement against the data as twinned, each with its operator on the Miller indices (in
    // the basis of the cell the model is written in) and its fraction; the first is h,k,l. Empty: not twinned.
    struct TwinDomain {
        std::string op;
        double fraction = 0;
    };
    std::vector<TwinDomain> twin;
    // The table the atoms scattered with in what the programs computed from the model (ScatteringFactorSource), as
    // _atom_type.scat_source; empty: not stated.
    std::string scat_source;
};

// The atoms' scattering factors in rugnux (FormFactors, image_analysis/structure_refinement/ModelGrid.h), as a
// model file names their source: the X-ray table's, or the electron table's.
std::string ScatteringFactorSource(bool electrons);
// `source` (ModelRecord::scat_source) in the mmCIF block of a model: of every atom type of its _atom_type loop, and
// as the one item where the block has none (the record sent to the writer). Nothing where empty.
void AddScatteringSource(gemmi::cif::Block &block, const std::string &source);
// And read back from such a block.
std::string ScatteringSource(gemmi::cif::Block &block);

// `twin` (ModelRecord) in the mmCIF block of a model, where depositions carry it: the domains as
// _pdbx_reflns_twin, and _refine.details saying what that makes of the R factors beside it. Nothing where empty.
void AddTwinDomains(gemmi::cif::Block &block, const std::vector<ModelRecord::TwinDomain> &twin);
// And read back from such a block.
std::vector<ModelRecord::TwinDomain> TwinDomains(gemmi::cif::Block &block);

// Write `placed` - the atomic model as ValidateAgainstModel left it, re-fractionalized into the data
// cell and moved by the rigid-body step - to `output_prefix`_model.cif, and to `_model.pdb` as well where a PDB can express the cell. The molecule the input carried
// comes with it: chains, residues, ligands, waters, B-factors, occupancies, anisotropic Us. What the input said of its
// own origin does not, and `record` is written in its place (SetModelRecord).
//
// `cell` and `space_group` must be the ones the reflection files beside it are written in, i.e. the
// unit cell and DiffractionExperiment::GetSpaceGroupOrP1() that WriteReflections is given after
// AdoptModelFrame has settled the enantiomorph. The cell is always taken; the group is taken wherever
// the model's coordinates obey it, which is the ordinary case. Where they do not - data merged in a
// supergroup of the model's group, or in the other hand - the model keeps its own group and a warning
// says the two files disagree, because a label whose operations the coordinates contradict makes a
// refinement program build a different structure and say nothing.
void WritePlacedModel(const gemmi::Structure &placed,
                      const UnitCell &cell,
                      const gemmi::SpaceGroup &space_group,
                      const std::string &output_prefix,
                      Logger &logger,
                      const ModelRecord &record = {});

// The mmCIF text of `placed` exactly as WritePlacedModel writes it to <prefix>_model.cif, in memory.
std::string PlacedModelMmcif(const gemmi::Structure &placed, const UnitCell &cell,
                             const gemmi::SpaceGroup &space_group, const ModelRecord &record = {});
